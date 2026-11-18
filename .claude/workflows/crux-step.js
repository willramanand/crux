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
// verify (bool: net/save/security fixes), maxRounds (default 2), next (next step line for STATE.md).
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
    gates: { type: 'string', description: 'exit gate results with counts' },
    gaps: { type: 'string', description: 'plan gaps / deviations / D-numbers; empty if none' },
    summary: { type: 'string', description: '<= 6 lines caveman' },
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
  `FINISH: exit gate per brief.md (check-cpp -RequireCommitted rc 0, fast ctest, perf-gate) on rebased tip; ` +
  `tick roadmap; STATE.md <= 40 lines, NEXT = ${a.next || 'next roadmap step with exact doc sections'}.`,
  { label: `build:${step}`, phase: 'Build', agentType: builderType, schema: REPORT })
if (!built || built.status === 'blocked') return { step, stage: 'build', built }

let review = null, fixes = [], rounds = 0
while (true) {
  review = await agent(
    `Repo C:\\repos\\cairn. rules: docs/agents/brief.md "Reviewers / verifiers". Review step **${step}**: ` +
    `\`git -C ${wt} diff main...${branch}\` + touched functions only. Builder exit gate reported: ${built.gates}. ` +
    `Blockers + shoulds only matter; nits batched. pass = no blocker/should.`,
    { label: `review:${step}:${rounds}`, phase: 'Review', agentType: 'reviewer', effort: reviewEffort, schema: REVIEW })
  if (!review) return { step, stage: 'review', built, fixes }
  const real = review.findings.filter(f => f.severity !== 'nit')
  if (review.pass || real.length === 0) break
  if (rounds >= maxRounds) return { step, stage: 'review-exhausted', built, fixes, review }
  rounds++
  const fix = await agent(
    `${common}\nFix round ${rounds} for step **${step}**. Fix exactly these findings, each in the commit that ` +
    `introduced the code where practical (fixup + autosquash, GIT_SEQUENCE_EDITOR=true), else a new focused commit. ` +
    `Finding unclear or needs design -> status blocked.\nFINDINGS:\n${JSON.stringify(real, null, 1)}\n` +
    `Then exit gate per brief.md on rebased tip.`,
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
return { step, stage: 'ready', branch, built, fixes, review, verdict,
  nits: review.findings.filter(f => f.severity === 'nit') }
