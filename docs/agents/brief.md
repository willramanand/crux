# Agent brief rules (builders, reviewers, verifiers)

Lead briefs say "rules: docs/agents/brief.md" instead of pasting these. Read once at start.

## All agents
- Writing `.cx`: read `docs/agents/crux-for-agents.md` (Rust / C / Zig -> Crux table, doctest-checked) and look
  up std items in `docs/std-index.md` (generated) instead of guessing.
- Suspected compiler/std bug while writing .cx: minimal repro first (<= 15 lines), then friction-log entry or
  debt row with the repro; never silent workaround.
- Start: read `STATE.md` only, then only the doc sections / lines the brief names (offset/limit, grep first).
  Never read whole files > 300 lines.
- Never run `C:\repos\cairn\build\cruxc.exe` (locks lead rebuilds): build in your worktree or a private copy.
- Scratch / build dirs only under `C:\repos\tmp\<short>\` (MAX_PATH), never `C:\` root; delete when done.
- Shell: no `cd` + rm / rmdir / git in one call (absolute paths, `git -C`); scripts via Write tool, no heredocs,
  no bare `git stash`; stop only PIDs you started, never by image name.
- Output filtered: logs to scratch files, read failure lines / summaries (`--output-on-failure`, `| tail`).
  Chain independent queries in one call; build + test in one call.
- Commands > 4 min -> `run_in_background` to a log; never idle > 4.5 min between tool calls.
- Host shared with heavy Vortex builds: timing only under `scripts/host_lease.py`, CPU time, paired interleaved runs.
- One report at the end, caveman ultra. No interim status text while waiting.

## Crew models (user 2026-11-18)
- Opus `planner` turns each step into a written plan: files, functions / seams, pattern to copy, tests + expected
  values, gates, D-numbers. `builder-sonnet` builds from that plan and takes fix rounds from written findings.
- Opus `builder` only when judgement is the work: hard debugging, perf investigation, security-sensitive design,
  or a Sonnet build that stalled / reported a gap twice.
- Reviewers + verifiers stay Opus, fresh, read-only. Sonnet builds always get a reviewer at full effort for the area.
- Steps run through `.claude/workflows/crux-step.js` (build -> review -> fix rounds -> optional verify); the lead
  wakes once per step, merges, logs tokens.
- Sonnet builder hits a gap the plan does not cover -> stop + report the gap; never improvise design.
- Walls before building (user 2026-11-18, after 4 blocked 10a runs ~480k): a phase plan or step that relies on an
  external API / format / test gate gets a read-only feasibility audit first (every feature -> API call / gate rule,
  all gaps listed at once, like `fast-builds-p1b-capi-audit.md`). Builders: when a gate first runs, list EVERY
  failure class before fixing any; the brief names which expectation changes are allowed.

## Builders
- Branch per brief, base `main`; rebase onto `main` tip before reporting. Never merge, never push.
- Commits: focused conventional, each builds alone, body = why. NO `Co-Authored-By`, `Claude-Session` or
  "Generated with" trailers. Stage only files you touched.
- Open calls: design-doc default; user-overridable calls -> next free D-number in the doc "Calls" section +
  STATE.md "User review" line. Technical detail -> doc implementation notes. Never wait for the user.
- FAST MODE (user 2026-11-20: "move fast, harden later"; goal = flesh out the language; harden when issues appear + HX1 before S1 fmt, HX2 before G1 Rhift):
  - Tests: a few example tests per feature (happy path + the main error); targeted per edit. No RED / mutant
    proofs, no seeded oracles or fuzz harnesses, no per-commit test runs. Exception: a bug fix still gets one test
    shown failing on old code. Soundness (borrow / type checker accepts) and net / save / untrusted-input code keep
    full tests.
  - Exit gate on the rebased tip, once: `gates.ps1 -Gates G1,G2` + targeted tests. Late fix -> rerun only what it
    touches. G8 tidy, G7 perf-gate, G3 full ctest, G4 Linux, G10 TSan, G5, G6 = phase end only (unless the plan
    names one). Each-commit-builds = incremental G1 per commit, no tests.
  - Skipped checks, review shoulds / nits, deferred edge cases -> one line each in `docs/hardening-debt.md`
    (area, what, file:line). Never silently skip.
- Gates never weakened: no golden re-record or counter re-record without a reason in the commit, no skipped /
  loosened tests.
- Perf A/B (Release, paired, A/A) only on steps that claim a perf change; else counters + `scripts/perf_gate.py`.
- Phase end gate (pre-push): G1 G8 G2 G7 G12 G3 (G12 = Linux Release compile in WSL; SKIP line without WSL). G4 Linux / G10 TSan / fuzz -> HX (unless the phase is about
  Linux codegen or threading). Main must be pushable at each phase end.
  Never edit `src/config.hpp.in` @...@ lines by formatter.
- Size: step > 2 commits -> lead splits into one builder per commit. Budget: aim <= 40 turns; hard stop ~120 turns / ~200k context -> commit what builds, IN FLIGHT line in STATE.md
  (done, next sub-task, files, gotchas), report PARTIAL.
- Code moves by script, never retyped.
- Token economy: gates through `scripts/gates.ps1` (one line per gate, logs to files; open a log only for a failing
  gate, grep it). Never cat whole logs / files > 300 lines. Each tool call re-sends your context: batch reads.
  Usage: `pwsh -NoProfile -File scripts/gates.ps1 [-Gates G1,G8,G2,G7] [-Worktree p] [-BuildDir d] [-LogDir d]
  [-SnapshotRef d]` (default = exit gate: build, check-cpp, fast ctest, perf-gate; G3 full ctest, G4 Linux, G5 IR
  snapshot diff, G6 lowering escapes only when named; logs in `C:\repos\tmp\gates-<branch>`; last line `ALL PASS`
  or `FAIL: G..`; > 4 min -> `run_in_background`).
- Finish: rewrite STATE.md (<= 40 lines): NOW = step done + commits, NEXT = brief's next step with exact
  doc sections / lines.
- Report (<= 15 lines): done / PARTIAL, branch + commits, key numbers vs budget, gates with counts, deviations,
  D-numbers, turns, time split.

## Reviewers / verifiers (read-only)
- No edits, no commits. Read the diff + touched functions, not whole files. Probe risky paths only, capped.
- Report: PASS or findings (severity, file:line, problem, fix); `TESTED <sha>` if you ran tests.
- Verifier: re-check fixed findings + gates, not a full re-attack.
- Effort: medium by default; high only for net / save / security / untrusted-input parsing and phase end.
- Reviewer trusts the builder's exit-gate counts; reruns only tests touching a finding.
- FAST MODE: blocker = a real bug users hit (wrong result, crash, unsound accept, data loss, security hole) or a
  feature that does not work as specified. Missing tests, edge cases, style, docs, perf = should / nit, which go to
  `docs/hardening-debt.md`, not a fix round. Do not demand RED proofs or extra test matrices.
- Bug carry (user 2026-11-20): a should that is a user-visible bug (wrong edit, wrong / missing result in a
  normal case) is prefixed `BUG:` in the problem text. The lead puts every `BUG:` should into the lane's next
  step brief as its FIRST commits (one quick fix + one example test each, ~5 min). Skipped checks, test
  matrices, caps, docs stay in the debt list for HX.

## Token log
- Lead appends one row per agent to `docs/agents/tokens.csv`: date,step,role,model,tokens,tool_uses,minutes.
  Read it at phase end to see what saves tokens.
