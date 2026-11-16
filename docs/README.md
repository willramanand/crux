# Cairn design and implementation handoff

Start with `Cairn_Language_Spec_v0.md`. Give a coding agent both that file and `Cairn_Code_Agent_Prompt.md`; the prompt assumes the specification is available in its workspace.

| File | Purpose |
| --- | --- |
| `Cairn_Language_Spec_v0.md` | Language design, safety rules, implementation stages, ABI, portability, tooling |
| `Cairn_Code_Agent_Prompt.md` | Ready-to-use implementation instructions |
| `conformance_cases.json` | Positive, rejected, and runtime-failure seed programs |
| `diagnostics.schema.json` | Machine-readable checking-output contract |
| `diagnostic_example.json` | Schema-valid example showing move origin and invalid later use |
| `design_manifest.json` | Machine-readable settled decisions, milestones, and files |

Version: design draft 0.1, 16 November 2026. No Cairn compiler has been implemented or executed by this package. The examples are specification fixtures. JSON/schema and package-consistency checks validate the handoff data; they do not validate language soundness.

The synchronous core is the first implementation contract. Later concurrency features have explicit design gates for atomic ordering and cancellation representation. Read those gates before implementing them. Do not treat all target platforms or reserved CLI commands as available merely because they appear in the design.

AI-agent friendliness comes from predictable syntax, explicit effects and ownership, stable structured diagnostics, capabilities/symbol/API/ABI queries, safe content-hashed edits, canonical formatting, and reproducible verification. There is no separate AI-only language dialect.
