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

phase('Build')
const built = await agent(
  `${common}\nImplement step **${step}** exactly per this plan. Plan gap -> stop, status blocked, say the gap.\n` +
  `PLAN:\n${a.plan}\n` +
  `Gates: run \`scripts/gates.ps1\` (one summary line per gate, logs in its log dir) instead of separate ` +
  `build / ctest / check-cpp calls; open a log only for a failing gate (grep, not whole file).\n` +
  `Gate scope (user 2026-11-20): per step only G1 G8 G2 G7 + targeted ctest/tests for what changed. Heavy gates ` +
  `(G3 full ctest, G4 Linux, G10 TSan, G5, G6) only when the step is a phase end or its plan names one.\n` +
  `Gate economy (user 2026-11-20): while developing, build + targeted tests only, never gates.ps1. Run the gate ` +
  `set ONCE on the final rebased tip. A late fix after that (tidy, nit, rebase conflict) reruns only the gate it ` +
  `touches (tidy -> G8; code -> G1 + targeted tests + G2) - never the whole set again. Each-commit-builds check = ` +
  `incremental build of each commit (G1 only), no tests per commit.\n` +
  `FINISH: exit gate per brief.md (check-cpp -RequireCommitted rc 0, fast ctest, perf-gate) on rebased tip; ` +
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
    `Blockers + shoulds only matter; nits batched. pass = no blocker/should. Do not rerun gates the builder ` +
    `reported on the same tip sha; run only tests that check a specific suspicion.${prior}`,
    { label: `review:${step}:${rounds}`, phase: 'Review', agentType: 'reviewer', effort: reviewEffort, schema: REVIEW })
  if (!review) return { step, stage: 'review', built, fixes }
  // User 2026-11-20 (speed a): only blockers get an in-step fix round; shoulds + nits carry into the lane's next
  // step as its first commits. fixShoulds (net / save / security / file-format steps) keeps shoulds in-step.
  const real = review.findings.filter(f => f.severity === 'blocker' || (a.fixShoulds && f.severity === 'should'))
  if (real.length === 0) break
  if (rounds >= maxRounds) return { step, stage: 'review-exhausted', built, fixes, review }
  rounds++
  const fix = await agent(
    `${common}\nFix round ${rounds} for step **${step}**. Fix exactly these findings, each in the commit that ` +
    `introduced the code where practical (fixup + autosquash, GIT_SEQUENCE_EDITOR=true), else a new focused commit. ` +
    `Finding unclear or needs design -> status blocked.\nFINDINGS:\n${JSON.stringify(real, null, 1)}\n` +
    `Then on the rebased tip rerun only the gates the fix touches (tidy -> G8; code -> G1 + targeted tests + G2), ` +
    `not the whole set.`,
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
