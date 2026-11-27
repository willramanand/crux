export const meta = {
  name: 'crux-step',
  description: 'One Crux roadmap step: builder -> Opus review -> Sonnet fix rounds -> optional verifier; lead wakes once',
  whenToUse: 'Run one planned roadmap step end to end. args: {step, branch, plan, builder?, reviewEffort?, verify?, maxRounds?}',
  phases: [
    { title: 'Build', detail: 'builder-sonnet (or builder) implements the written plan' },
    { title: 'Review', detail: 'fresh Opus reviewer, read-only' },
    { title: 'Fix', detail: 'fresh Sonnet builder per round from written findings' },
    { title: 'Verify', detail: 'fresh Opus verifier, only when asked' },
  ],
}

// args: step (id/title), branch (step branch name), plan (full written plan text or doc path + section),
// builder ('builder-sonnet' default | 'builder'), reviewEffort ('medium' default | 'high'),
// verify (bool: net/save/security fixes), maxRounds (default 2), next (next step line for STATE.md),
// fixShoulds (bool: net/save/security/file-format steps fix shoulds in-step; else only blockers, shoulds carry).
const a = args || {}
const step = a.step, branch = a.branch
const wt = `C:\\repos\\cairn\\.claude\\worktrees\\${branch}`
const builderType = a.builder || 'builder-sonnet'
const reviewEffort = a.reviewEffort || 'medium'
const maxRounds = a.maxRounds || 2
const phaseEnd = !!a.phaseEnd // phase end step: full gate set + pre-push readiness

const REPORT = {
  type: 'object',
  properties: {
    status: { type: 'string', enum: ['done', 'partial', 'blocked'] },
    commits: { type: 'array', items: { type: 'string' } },
    gates: { type: 'string', description: 'one line per gate: G<n> pass|fail <count>; <= 10 lines total' },
    gaps: { type: 'string', description: 'plan gaps / deviations / D-numbers, <= 8 lines caveman; empty if none' },
    summary: { type: 'string', description: '<= 4 lines caveman' },
  },
  required: ['status', 'commits', 'gates', 'gaps', 'summary'],
}
const REVIEW = {
  type: 'object',
  properties: {
    pass: { type: 'boolean' },
    findings: {
      type: 'array',
      items: {
        type: 'object',
        properties: {
          severity: { type: 'string', enum: ['blocker', 'should', 'nit'] },
          where: { type: 'string' },
          problem: { type: 'string' },
          fix: { type: 'string' },
        },
        required: ['severity', 'where', 'problem', 'fix'],
      },
    },
    tested: { type: 'string', description: 'TESTED <sha> or empty' },
  },
  required: ['pass', 'findings', 'tested'],
}

const common = `Repo C:\\repos\\cairn. rules: docs/agents/brief.md (read once). Worktree ${wt} on branch ${branch}` +
  ` (create from local main tip with \`git -C C:/repos/cairn worktree add ${wt} -b ${branch} main\` if missing; reuse if present).`

// resume (string): prior session died mid-step; builder inspects branch + worktree, finishes, never redoes.
// verifyOnly ({gates, review, fixes}): build + review already passed; run only the verifier.
if (a.verifyOnly) {
  phase('Verify')
  const v = await agent(
    `Repo C:\\repos\\cairn. rules: docs/agents/brief.md "Reviewers / verifiers". Verify step **${step}** on ` +
    `${branch} vs main: re-check the fixed findings + gates only. Prior reviewer ${a.verifyOnly.review || 'did not test'}. ` +
    `Fixed findings: ${a.verifyOnly.fixes || 'see branch commits'}`,
    { label: `verify:${step}`, phase: 'Verify', agentType: 'verifier', schema: REVIEW })
  return { step, stage: 'ready', branch, verdict: v && { pass: v.pass, findings: v.findings.map(f => `${f.severity} ${f.where}: ${f.problem}`.slice(0, 220)) } }
}
phase('Build')
const built = await agent(
  `${common}\n${a.resume ? `RESUME, DON'T REDO: prior session died mid-step. ${a.resume} Inspect \`git -C ${wt} log main..${branch}\` + ` +
  `\`git -C ${wt} status\` first; keep committed work, finish what is missing, run the exit gate, report.\n` : ''}` +
  `Implement step **${step}** exactly per this plan. Plan gap -> stop, status blocked, say the gap.\n` +
  `PLAN:\n${a.plan}\n` +
  `Gates: run \`scripts/gates.ps1\` (one summary line per gate, logs in its log dir) instead of separate ` +
  `build / ctest / check-cpp calls; open a log only for a failing gate (grep, not whole file).\n` +
  `FAST MODE (user 2026-11-20, brief.md "FAST MODE"): move fast, harden later. A few example tests per feature, ` +
  `no RED proofs / oracles / fuzz for features (bug fixes: one failing-on-old test). While developing: build + ` +
  `targeted tests only. ${phaseEnd ? 'PHASE END: run G1 G8 G2 G7 G3 (G4 / G10 only if the plan says) once on the ' +
  'final tip; also work the phase\'s lines in docs/hardening-debt.md that the plan names.' : 'Exit gate ONCE on ' +
  'the final rebased tip: gates.ps1 -Gates G1,G2 + targeted tests. No G8 / G7 / G3 / G4 / G10 unless the plan ' +
  'names one. Before each commit run clang-format -i --style=file on touched C++ files. Before reporting run clang-tidy (C:/Program Files/LLVM/bin/clang-tidy.exe -p <your build dir> --warnings-as-errors=*) on every .cpp you touched (incl. .cpp files that #include a .inc you changed) and fix all findings: the push gate G8 refuses them.'} Late fix -> rerun only what it touches. Each-commit-builds = incremental G1 per commit. Skipped ` +
  `checks / deferred edge cases -> one line each in docs/hardening-debt.md.\n` +
  `NO TIME BOX (user 2026-11-24): finish the whole plan; only your token budget stops you. Near the budget -> ` +
  `stop at the last coherent slice (builds, tested, usable), status done, list the remaining slices in gaps and ` +
  `set STATE NEXT to "<step> slice 2: <what>, <doc section>". Perf / DX steps are features: keep their own ` +
  `measurement (counters / A/B the plan names).\n` +
  `FINISH: exit gate as above on rebased tip; ` +
  `tick roadmap; STATE.md <= 40 lines, NEXT = ${a.next || 'next roadmap step with exact doc sections'}.`,
  { label: `build:${step}`, phase: 'Build', agentType: builderType, schema: REPORT })
if (!built || built.status === 'blocked') return { step, stage: 'build', built }

let review = null, fixes = [], rounds = 0
while (true) {
  const prior = rounds === 0 ? '' :
    ` RE-REVIEW after fix round ${rounds}: check only that these fixed findings are fixed + the fix diff ` +
    `(commits after the sha in the last review's "${review && review.tested}") adds no blocker; do not ` +
    `re-review the whole step. Fixed: ${JSON.stringify(fixes.map(f => f && f.summary))}.`
  review = await agent(
    `Repo C:\\repos\\cairn. rules: docs/agents/brief.md "Reviewers / verifiers". Review step **${step}**: ` +
    `\`git -C ${wt} diff main...${branch}\` + touched functions only. Builder exit gate reported: ${built.gates}. ` +
    `FAST MODE (brief.md): blocker = real user-facing bug / unsound accept / security hole / feature not per spec; ` +
    `missing tests, edge cases, style, perf = should or nit (carried to docs/hardening-debt.md, no fix round). ` +
    `Scope left for a later slice and written down (Left list + STATE NEXT) = nit, never should / blocker. ` +
    `pass = no blocker. Prefix the problem text of a should with "BUG: " when it is a user-visible bug in a normal ` +
    `case (lead carries those into the lane's next step). Time box ~10 min: diff + touched functions, no broad probing. Do not rerun gates the builder ` +
    `reported on the same tip sha; run only tests that check a specific suspicion.${prior}`,
    { label: `review:${step}:${rounds}`, phase: 'Review', agentType: 'reviewer', effort: reviewEffort, schema: REVIEW })
  if (!review) return { step, stage: 'review', built, fixes }
  // User 2026-11-20 (speed a): only blockers get an in-step fix round; shoulds + nits carry into the lane's next
  // step as its first commits. fixShoulds (net / save / security / file-format steps) keeps shoulds in-step.
  // A should that only asks the lead to accept a re-slice has no code fix: never spend a fix round on it.
  const leadCall = f => /^\s*lead\b/i.test(f.fix) || /no code change/i.test(f.fix)
  const real = review.findings.filter(f => f.severity === 'blocker' ||
    (a.fixShoulds && f.severity === 'should' && !leadCall(f)))
  if (real.length === 0) break
  if (rounds >= maxRounds) return { step, stage: 'review-exhausted', built, fixes, review }
  rounds++
  const fix = await agent(
    `${common}\nFix round ${rounds} for step **${step}**. Fix exactly these findings, each in the commit that ` +
    `introduced the code where practical (fixup + autosquash, GIT_SEQUENCE_EDITOR=true), else a new focused commit. ` +
    `Finding unclear or needs design -> status blocked.\nFINDINGS:\n${JSON.stringify(real, null, 1)}\n` +
    `Then on the rebased tip rerun only the gates the fix touches (tidy -> G8; code -> G1 + targeted tests + G2), ` +
    `not the whole set. Non-blocking extras you notice -> docs/hardening-debt.md line, not code. LAST before ` +
    `report: \`"C:/Program Files/LLVM/bin/clang-format.exe" -i\` on every C/C++ file the branch changes vs main, ` +
    `fixup + autosquash if diff (lead merge fails on any clang-format diff).`,
    { label: `fix:${step}:${rounds}`, phase: 'Fix', agentType: 'builder-sonnet', schema: REPORT })
  fixes.push(fix)
  if (!fix || fix.status === 'blocked') return { step, stage: 'fix', built, fixes, review }
}

let verdict = null
if (a.verify && fixes.length) {
  verdict = await agent(
    `Repo C:\\repos\\cairn. rules: docs/agents/brief.md "Reviewers / verifiers". Verify step **${step}** on ` +
    `${branch} vs main: re-check the fixed findings + gates only. Prior reviewer ${review.tested || 'did not test'}. ` +
    `Fixed findings: ${JSON.stringify(fixes.map(f => f && f.summary))}`,
    { label: `verify:${step}`, phase: 'Verify', agentType: 'verifier', schema: REVIEW })
}
// Compact result: every notification stays in the lead's context for the rest of the session.
const cut = (s, n) => (s && s.length > n ? s.slice(0, n) + '...' : s || '')
const line = f => cut(`${f.severity} ${f.where}: ${f.problem} -> ${f.fix}`, 220)
return {
  step, stage: 'ready', branch,
  commits: built.commits, gates: cut(built.gates, 600), gaps: cut(built.gaps, 700), summary: built.summary,
  fixes: fixes.map(f => f && cut(`${f.status}: ${f.summary}`, 300)),
  findings: review.findings.map(line),
  verdict: verdict && { pass: verdict.pass, findings: verdict.findings.map(line) },
}
