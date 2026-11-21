# Hardening debt (fast mode, user 2026-11-20)

"Move fast, harden later": steps skip heavy checks and carry non-blocking review findings here. The hardening
pass (ROADMAP `HX`, after H9, before G1 Rhift) works this list top to bottom. One line per item:
`- [ ] <area> | <what> | <file:line or doc section> | <step that deferred it>`.

## Skipped per-step checks (fast mode default, run at phase ends / HX)
- [ ] all | G8 tidy, G7 perf-gate, G3 full ctest, G4 Linux, G10 TSan per step -> phase end only | gates.ps1 | fast mode
- [ ] all | RED / mutant proofs for feature guards, seeded oracles, fuzz harnesses for new features | brief.md | fast mode

## Review carries
- [ ] lsp | R3c.2 shoulds + nits carried as R3c.3's first commits (refusal-rule tests, import stamp race) | editor-tooling-r3.md ### R3c.2 | R3c.2

## Parked
- (none yet)
