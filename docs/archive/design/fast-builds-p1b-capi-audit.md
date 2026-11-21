# P1b 10a-2 C API audit (LlvmSink)

Read-only audit 2026-11-18, before any LlvmSink code. Headers: `third_party/llvm/include/llvm-c/`; table:
`src/codegen/llvm_api.def`. Result: no hard C API wall once D26 lands. ~57 new `.def` lines; all exported by
`LLVM-C.dll` (Win) and `libLLVM-23.so` (Linux, 16-symbol subset checked).

## Feature map (Core.h line)

- Types: `IntTypeInContext` 1446, `Float` 1506, `Double` 1511, `PointerTypeInContext` 1825, `Void` 1914,
  `StructTypeInContext` 1633, `ArrayType2` 1777, named `StructCreateNamed` 1654 + `StructSetBody` 1669.
- Module: `SetDataLayout` 939 (call before first instruction, W4), `SetTarget`.
- Globals: `AddGlobal` 2986, `SetInitializer` 3002, `SetLinkage` 2848, `SetUnnamedAddress` 2857,
  `SetGlobalConstant` 3008.
- Init: Integer `ConstIntOfString` 2448; Zero `ConstNull` 2362; double `ConstFPFromBits` 2519, float `ConstReal`
  2495 (quiets sNaN; Crux floats come from C++ doubles, quiet); Bytes `ConstStringInContext2` 2589 with
  DontNullTerminate=0 (type is `[n+1 x i8]`); Array `ConstArray2` 2674.
- Constants: `GetPoison` 2386, `ConstInt`, `IsAConstantInt` + `ConstIntGetZExtValue` 2527.
- Functions: `AddFunction`, `GetParam` 3348, `GetNamedFunction` 1292, `GlobalGetValueType` 2867. Runtime preamble
  (4 declares, `crux_panic` noreturn) emitted unconditionally; intrinsics by name (Function ctor adds attrs).
- Attributes: `GetEnumAttributeKindForName` 700 + `CreateEnumAttribute` 707; `CreateStringAttribute` 781;
  `CreateTypeAttribute` 725 (sret); `AddAttributeAtIndex` 3284; call-site `AddCallSiteAttribute` 4190.
  `captures(none)` = `CreateEnumAttribute(kind("captures"), 0)`; look kind up by name, kind 0 = stop.
- Blocks: `CreateBasicBlockInContext` 3813, `AppendExistingBasicBlock` 3805.
- Instructions: `BuildAlloca` 4987, `BuildLoad2` 4993, `BuildStore` 4996, `BuildGEP2` 4998,
  `BuildInBoundsGEP2` 5002, `BuildICmp` 5100, `BuildFCmp` 5103, `BuildBinOp` 4881, `BuildFNeg` 4892,
  `BuildCast` 5078, `BuildExtractValue` 5135 / `BuildInsertValue` 5138 (one index; path size != 1 = internal
  error), `BuildPhi` 5108 + `AddIncoming` 4513, `BuildSwitch` 4708 + `AddCase` 4757, `BuildCall2` 5110, br 4704,
  cond br 4705, ret void 4699, unreachable 4728.
- Frame seam: keep last frame instruction, `PositionBuilderBefore` 4603 / `GetFirst/NextInstruction` 3901/3972.
- D22: `ContextSetDiscardValueNames` 649, `CloneModule` 850, `PrintModuleToString` 1036,
  `CreateMemoryBufferWithMemoryRangeCopy` 5265, `VerifyModule` (Analysis.h 45).

## Walls + lead calls

- **W1a IRBuilder always folds constants** (C API has no no-fold builder). Folded `icmp` -> `IsAConstantInt` true
  -> `widen_bool` skips `zext` -> `%vN` drift. **D27 (lead):** LlvmSink `Ref` = per-sink record
  `{value, literal}`; `known_bool` answers only for `integer()`/`boolean()` results, like TextSink. Raw pointer
  unusable (constants uniqued). Builder compares Refs only for slots/roots (abi.cpp:185, ir.cpp:113). Alt: D22
  strips local names.
- **W1b (latent) folded constant GEP on a global** differs by datalayout (instsimplify folds to i8 GEP). No global
  is a GEP base today (ir.cpp:59-66, expressions.cpp:10/329). Default: `llvm-sink` unit test pins the case.
- **W2 names** via the `LLVMBuild*` name argument only; never `SetValueName2` on a folded result (all-zero GEP
  returns `@g`). Void calls get `""`.
- **W3 attributes arrive as strings.** **D28 (lead):** structured attributes in the builder (enum list + string
  pairs + type attr), like 9b initializers; TextSink spelling unchanged (G5 byte-identical). Rejected: string
  tokenizer in LlvmSink (second parser of our own output).
- **W4** `SetDataLayout` before first instruction; tests give both sinks the same datalayout
  (`tests/ir_builder.cpp:23` passes empty).
- **W5** named structs in a shared context get renamed (`%T.0`): one context per built module (tests + check).

## Plan fixes for '### 10a'

- Bytes: DontNullTerminate=0. Names via Build argument, not `SetValueName2`. Add runtime preamble + `SetDataLayout`.
