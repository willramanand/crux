# H8 Freestanding + bare metal

Status: design (H8.0, 2026-11-23). Spec: `docs/Crux_Language_Spec.md` "Freestanding targets and runtime hooks"
(:1524-1580), Build conditions rule 2 (:1507-1510), E0810-E0816 (:1798-1804), calls SH4-SH7, SH11; amendment §1, §10.
Goal: one language from kernel to app (H8.7 two-ends gate); a freestanding build links zero hidden runtime.

## Problem
- Runtime hosted-only: one object `runtime/panic.c` (includes `runtime/args.c` :390, `runtime/stdout.c` :392; stdio,
  stdlib, windows.h, unwind), host triple only (`CMakeLists.txt:153-208`), always linked (`src/main.cpp:1503-1528`:
  CGU objects, panic.o, vendored libs, int128.a).
- Link = captured host clang driver line with CRT (`scripts/link_command.cmake`, `src/codegen/link.cpp:134`); x86-64
  hosts only (link_command.cmake:13-16).
- Backend: X86 only (`src/codegen/emit.cpp:42-45`); TM CPU "x86-64", PIC fixed (`emit.cpp:212-219`,
  `src/codegen/emit.hpp:15`; roadmap's `emit.cpp:65-70` / `emit.hpp:14` refs are stale). Targets = 6 hosted rows
  (`src/target.cpp:36-56`); `native_target_available` = host x64 Win / Linux (`target.cpp:149-153`).
- No hooks: `crux_panic`, `crux_rt_allocate` trio are fixed C definitions (`runtime/panic.c:159`, :311-321), declared
  by lowering (`src/lowering/module.cpp:318-343`).
- Std: `io`, `fs`, `env`, `process` import `std::sys::{windows, posix}` by condition; no tier marking.
- Spec rule 3 gap: compiler-rt builtins have no generic `memcpy` / `memset` / `memmove` (ARM EABI aliases only).
- QEMU: WSL has `qemu-system-x86_64` + OVMF (`/usr/share/OVMF`); no aarch64 / riscv64 system emulators; Windows
  `C:\Program Files\qemu` holds only qemu-ga / nbd tools.

## Approach
1. Profiles = target-table rows + knob struct (cpu, features, red_zone, float, code_model, relocation, object
   format, linker flavor) -> TM (`emit.cpp:212-219`) + fn attrs (`src/lowering/abi.cpp:119-132`: add `noredzone`;
   `probe-stack` inline-asm already on for non-Windows OS -> none / uefi keep probes, spec rule 5).
   - none-x64: x86_64-unknown-none-elf; soft = `-mmx,-sse,-sse2,..,+soft-float`.
   - none-arm64: aarch64-unknown-none; soft = `-neon,-fp-armv8,+strict-align`.
   - none-riscv64: riscv64-unknown-none-elf; soft = rv64imac / lp64, hard = rv64gc / lp64d.
   - uefi-x64: x86_64-unknown-windows (COFF PE32+), os `uefi`, `efiapi` (H6.1).
2. Freestanding link: cruxc builds the lld line itself (`ld.lld` / `lld-link` beside the configured linker):
   `-nostdlib -static --gc-sections -e <entry>` (+ `-T`, H6.5); UEFI `/subsystem:efi_application /entry:
   /nodefaultlib`. No CRT, no captured driver line.
3. Runtime = lazy archive, hosted + freestanding: one member per role (default panic, default allocator, trace, test
   main, args, stdout). A user hook = strong symbol in a user object -> member never pulled (no weak symbols, ELF +
   COFF). Hosted hello world sheds unused members too (pay for what you use).
4. Hooks: annotated Crux fns, checked (E0810-E0814); compiler emits thin thunks under the fixed C names (`crux_panic`
   -> builds `std::panic::PanicInfo` -> user hook; `crux_rt_allocate` / `deallocate` / `reallocate` -> user hooks).
5. Freestanding runtime per triple x float ABI: compiler-rt soft-float + int128 + f16 builtins, mem* from LLVM libc
   `memory_utils` (same pinned checkout + license), `-ffreestanding -fno-builtin`, no FP regs in soft builds;
   embedded in cruxc like `embedded_int128` (`src/main.cpp:743-752`).
6. Std tiers by import closure: on family `freestanding`, a std module whose imports (active or inactive) reach
   `std::sys` -> E0813 with chain (`std::env -> std::io -> std::sys`); `new` / allocating APIs without allocator
   hooks -> E0814 at the use. No hand-kept table.
7. QEMU harness (Python, ctest label `freestanding`): boot fixture, read serial, exit via isa-debug-exit (x86) /
   semihosting (aarch64) / sifive_test (riscv64); missing emulator -> skip with reason (skip != pass).

## Decisions (default taken; user may overrule)
- D-H8.1 mem* = LLVM libc `memory_utils`; spec rule 3 text fixed in H8.2b. Alt: musl (MIT) / own Crux mem*.
- D-H8.2 Runtime as lazy archive members, hooks override by definition. Alt: separate freestanding object + defsym.
- D-H8.3 x86-64 QEMU boot = PVH ELF note + Crux module-level asm shim (32-bit entry -> page tables -> long mode ->
  entry), test fixture only; kernel ELF stays boot-protocol neutral. Alt: Limine (BSD-2) / GRUB multiboot2.
- D-H8.4 aarch64 / riscv64 `-kernel` gives no stack -> the user's entry is `@codegen::naked` asm that sets SP and calls
  Crux (manual shows it); the compiler adds no hidden startup.
- D-H8.5 Tier check by import closure (approach 6). Alt: per-module `@runtime::layer` marker.
- D-H8.6 Freestanding archives embedded per triple x float (~3 x 2); measure cruxc growth; > 1 MiB -> ship as
  toolchain files instead.
- D-H8.7 none-arm64 `+strict-align` (MMU off / device memory faults on unaligned); riscv64 runtime per float ABI
  (ELF e_flags reject mixing; E0816 catches it first).
- D-H8.8 QEMU legs run in the Linux (WSL) build; user installs `qemu-system-arm qemu-system-misc` (WSL apt) for
  aarch64 / riscv64 (agents never install); Windows leg skips with reason.
- D-H8.9 Hook ABI names fixed now = existing `crux_panic`, `crux_rt_allocate`, `crux_rt_deallocate`,
  `crux_rt_reallocate`; embeddable libraries (ROADMAP R6 row) inherit them. Entry = linker entry symbol, no thunk.
- D-H8.10 H8 doesn't wait for the R6 embeddable step: needs H5.1-H5.2, H6.1, H6.3-H6.5, H7.0b (AArch64 emission),
  H4.2 (H8.6 only). The R6 "No-libc runtime option" row reuses the H8.2a split.
- D-H8.11 `crux test` on freestanding deferred: tests run hosted; freestanding = QEMU fixtures. Alt: QEMU test runner.
- D-H8.12 UEFI: inline-asm stack probes (no `__chkstk`); entry may return a status `usize` (spec).

## File map
- Targets / backend: `src/target.cpp`, `src/target.hpp`, `src/codegen/emit.cpp`, `src/codegen/emit.hpp`,
  `src/codegen/llvm_api.def`, `src/codegen/link.cpp`, `src/codegen/link.hpp`, `scripts/link_command.cmake`.
- Frontend / lowering: `src/annotations.cpp` (`runtime` namespace :8-9), `src/checker.cpp`, `src/modules.cpp`,
  `src/project.cpp`, `src/lowering/abi.cpp`, `src/lowering/module.cpp`, `src/diagnostic_index.inc`, `src/main.cpp`
  (:99-101 capabilities status, :668 non-host refusal, :743-752 embed, :1503-1528 link inputs).
- Runtime: `runtime/panic.c`, `runtime/args.c`, `runtime/stdout.c`, `CMakeLists.txt:153-244`,
  `scripts/embed_runtime.cmake`, `src/runtime_embed.hpp`, `src/runtime_embed.cpp`, `tests/runtime_embed.cpp`,
  `third_party/compiler-rt/MANIFEST`, `scripts/vendor_llvm_headers.py`.
- Tests / docs: `tests/test_compiler.py`, `tests/llvm_smoke.cpp`, `tests/target_model.cpp`, `tests/test_manual.py`,
  `scripts/phase_end.ps1`, `docs/TARGETS.md`, `docs/PERFORMANCE.md`, spec, `docs/hardening-debt.md`.
- New: runtime/ member sources (panic_default.c, alloc_default.c, trace.c, test_main.c), third_party/llvm-libc/
  (mem* closure, shared with H7.7), stdlib/std/panic.cx, tests/freestanding/ (fixtures + qemu_run.py),
  examples/kernel/, scripts/two_ends.py, docs/manual/23-bare-metal.md.

## Steps (8)
- H8.1 [O] Profiles + knobs + codegen: rows, knob struct, manifest `[target.<profile>]` + cruxc flags (bounded parse),
  TM CPU / features / code model / reloc per profile, `noredzone`, RISCV init (AArch64 from H7.0b), predicates
  `os("none" | "uefi")`, `arch("riscv64")`, `family("freestanding")`, E0816 combos, capabilities `codegen_only`.
  Check: TM / fn attrs per knob (llvm_smoke); none-x64 soft object: no xmm / ymm / zmm, leaf fn with locals has
  `sub rsp` (no red zone); `code_model = "kernel"` -> `R_X86_64_32S`; E0816 per combo; knobs enter cache key.
- H8.2a [O] Runtime archive split + hosted hooks: members per role; `@runtime::panic / allocate / deallocate /
  reallocate`; E0810, E0811; hook list in module interface, O(modules) union; thunks; `std::panic::PanicInfo`.
  Check: hosted override (panic hook prints + exits 3; counting allocator sees `new`); E0810 / E0811 per case; hello
  world size <= before + pinned symbol list (no trace / test members); fingerprint bump.
- H8.2b [O] Freestanding runtime + link + tiers: per-triple archives (soft-float set measured like int128 step 2,
  union of `llvm-nm -u` over a corpus; mem* D-H8.1), lld direct link, `@runtime::entry`, E0812, E0813 (chain),
  E0814; spec rule 3 wording. Check: none-x64 / arm64 / riscv64 link with zero undefined symbols, no `.init_array` /
  `.ctors`, no PT_INTERP / DT_NEEDED; one test per code; f32 program in soft build links builtins only. Stop if a
  builtin needs libc.
- H8.3 [O] QEMU harness: x86-64 (PVH shim, COM1 0x3F8 port I/O asm, isa-debug-exit), aarch64 virt (PL011 0x0900_0000
  volatile, semihosting exit). Check: hello + exit code per present emulator; absent -> skip reason in ctest output; H7.1
  / H7.3 lane vectors rerun on none-arm64 (closes H7 aarch64 analysis-only); gdb-stub script (break entry, print local).
- H8.4 [O] uefi-x64: PE32+ EFI app via lld-link, `efiapi` entry, ConOut `OutputString` hello, `ResetSystem` shutdown.
  Check: OVMF run under QEMU (WSL) prints + exits; `llvm-readobj` subsystem EFI_APPLICATION, no imports.
- H8.5 [O] none-riscv64: row, per-target `direct_result_leaves` (`src/lowering/abi.cpp`; debt
  `docs/hardening-debt.md:74`), lp64 / lp64d C ABI, UART 16550 0x1000_0000 + sifive_test exit. Check: QEMU virt run;
  C ABI shapes == clang IR for twin signatures; e_flags float ABI per knob (`readelf -h`).
- H8.6 [O] M7 kernel + manual + security review + phase end: examples/kernel (IDT + `interrupt` timer H6.4, atomics in
  ISR H4.2, bump allocator via hooks, `new`); manual "Bare metal" doc-tested under QEMU (manual-doctest QEMU mode).
  Review: hooks (root-only, one per role, signatures), thunk symbols, linker inputs, knob parsing bounds.
  Check: kernel boots, N timer ticks counted, allocation works; doctest PASS; reviewer high; gates.
- H8.7 [O] Two-ends gate: scripts/two_ends.py builds kernel (QEMU) + app sample (HTTPS CLI; GUI after H9) from the same
  std; records size, build time, std modules + runtime members linked -> `docs/PERFORMANCE.md`; fails when the kernel
  gains hidden runtime (alloc, executor, unwind, static init: symbol + section scan); wired into
  `scripts/phase_end.ps1`. Check: planted `.init_array` / executor symbol -> red (shown), tip -> green.

## Verification plan
- Disassembly: none-x64 soft no vector regs; none-arm64 soft no `q` / `d` / `v` regs, strict-align -> no unaligned
  load on an H3 packed fixture; riscv64 soft no `f` regs; uefi PE headers (`llvm-readobj`).
- Link hygiene: `llvm-nm -u` empty after link; no `.init_array`, `.ctors`, `.CRT$XC*`, PT_INTERP, DT_NEEDED.
- Runs: QEMU per profile (x86-64 + UEFI available now; aarch64 / riscv64 after user install), O0 + O2.
- Hosted regression: full ctest Win + Linux after H8.2a; hello world size + symbol pin; G1-G9 (`scripts/gates.ps1`)
  per step, phase end all.

## Format bumps
- Cache key `crux-cache-5` (`src/noop.cpp:141`, `src/main.cpp:1090`) -> next free at H8.1 (target knobs; take the
  next number if H5 bumped first).
- Runtime fingerprint (`src/main.cpp:806`) +1 at H8.2a (split) and H8.2b (per-triple archives).
- capabilities JSON: profiles + status, `runtime::*` hooks (H8.1-H8.2a); module interface hash: hook list (H8.2a);
  `docs/TARGETS.md` rows (H8.1, H8.5); manifest `[target.<profile>]` keys (H8.1).

## Security review points
- H8.6: runtime hooks + C-host symbols (amendment §10); linker inputs (with H6.5); manifest knob parsing bounded at the
  trust boundary (count + length). Each mitigation gets a test.

## Dependencies
- Needs H5.1-H5.2, H6.1, H6.3-H6.5, H7.0b; H8.6 also H4.2. H8.2a can start early (hosted-only value: size + hook
  override). Feeds H9 / G only via the two-ends gate.

## Notes (filled per step)
