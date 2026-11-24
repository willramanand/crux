# P1b 10a-2 C API audit (LlvmSink)

Read-only audit 2026-11-18, before any LlvmSink code. Headers: `third_party/llvm/include/llvm-c/`; table:
`src/codegen/llvm_api.def`. Result: no hard C API wall once D26 lands. ~57 new `.def` lines; all exported by
`LLVM-C.dll` (Win) and `libLLVM-23.so` (Linux, 16-symbol subset checked).

Condensed at D4 (docs-consolidation.md): P1b done (0.3.12). Full audit (feature map per Core.h line, plan fixes for
`### 10a`): `docs/archive/design/fast-builds-p1b-capi-audit.md`. Kept here: the walls + lead calls that
`src/codegen/llvm_sink.hpp` / `sink_check.hpp` cite.

## Walls + lead calls

- **W1a IRBuilder always folds constants** (C API has no no-fold builder). Folded `icmp` -> `IsAConstantInt` true
  -> `widen_bool` skips `zext` -> `%vN` drift. **D27 (lead):** LlvmSink `Ref` = per-sink record
  `{value, literal}`; `known_bool` answers only for `integer()`/`boolean()` results, like TextSink. Raw pointer
  unusable (constants uniqued). Builder compares Refs only for slots/roots (abi.cpp:185, ir.cpp:113). Alt: D22
  strips local names.
- **W1b (latent) folded constant GEP on a global** differs by datalayout (instsimplify folds to i8 GEP). No global
  is a GEP base today (ir.cpp:59-66, expressions.cpp:10/329). Default: `llvm-sink` unit test pins the case.
  Fixed (fix-g3-main, R6a.4f's global stdout made it live): TextSink spells a GEP on `@g` / `null` / such a
  GEP with `integer()` indices as the same constant expression the IRBuilder folds to, and the builder
  counts no instruction for it (`Sink::folded`); `llvm-sink` `constant_gep_on_global` now asserts
  equivalence + equal counts. `known_sink_difference` stays as the classifier.
- **W2 names** via the `LLVMBuild*` name argument only; never `SetValueName2` on a folded result (all-zero GEP
  returns `@g`). Void calls get `""`.
- **W3 attributes arrive as strings.** **D28 (lead):** structured attributes in the builder (enum list + string
  pairs + type attr), like 9b initializers; TextSink spelling unchanged (G5 byte-identical). Rejected: string
  tokenizer in LlvmSink (second parser of our own output).
- **W4** `SetDataLayout` before first instruction; tests give both sinks the same datalayout
  (`tests/ir_builder.cpp:23` passes empty).
- **W5** named structs in a shared context get renamed (`%T.0`): one context per built module (tests + check).
