# Crux systems and hardware amendment

Approved user amendment, 19 November 2026. Fills gaps in sections 1-2 (M7 freestanding), 4 (statics, entry), 5
(numeric types), 6 (global allocator), 8 (panics, traces), 11 (operators), 12 (memory model gate), 13
(annotations), 14, 15 and 16 of `Crux_Language_Spec_v0.md`, in `Cairn_C_Interop_Addendum.md` (CI) sections 1, 2,
3, 6 and 10, and in `TARGETS.md`. Original attached artifacts remain unchanged. Source: systems audit 2026-11-19
(8 gaps). Roadmap: phases H1-H9 in `ROADMAP.md`. Open calls: "Calls" (SH1-SH36).

Tenet tags (every rule names the tenet it serves):
`T1` safe source never UB, unsafe ops only in `unsafe` (spec §1.1-2) · `T2` unsupported -> specific diagnostic ·
`T3` dev and release keep semantics and checks (§1.4) · `T4` mostly local analysis (§1.5) · `T5` no macros,
preprocessor, implicit conversions or automatic refcount (§1.6-7) · `T6` platform claim = host + runtime + link +
execution tests (§1.8) · `T7` few orthogonal features, explicit limitation over complex claim (§1.9) · `T8` no
hidden costs, no unproved optimizer attributes (§1.10, §15) · `T9` fast builds: no whole-program analysis,
per-module CGUs and caches keep working · `T10` no arbitrary limits · `T11` library rule: no global side effects,
embeddable · `T12` std bar: vendor/RFC specs, conformance vectors, fuzzing · `T13` C interop and predictable
performance on par with C/C++/Rust.

## 0. Shared mechanisms

### Built-in annotations
The approved `@target::` mechanism (spec §13 l.545, §16 l.625) becomes the only carrier for compiler directives.
Fixed built-in namespaces: `target`, `build`, `link`, `codegen`, `layout`, `runtime`. Each name declares its
attachment targets and typed compile-time arguments. Order within a stack never matters. Unknown name or wrong
attachment -> E0801, bad argument -> E0802, repeated or conflicting directive -> E0803. Every other namespace stays
a user annotation (E0901 until the §13 annotation design). Directives that affect ABI or layout enter the module
interface hash; `capabilities` lists all built-ins. [T7: one mechanism instead of a dozen keywords; T2; T4; T9]

### `never` result
`fn f(): never` never returns normally. `never` is valid only as a result type (including `extern <abi> fn` types).
A body that can reach its end or a `return` -> E0815. A call to a `never` function ends reachability, like
`while (true)` without `break` (Arrays amendment). Used by panic hooks, `std::process::abort`/`exit` and entry
points. [T7: smallest form, not a general bottom type; T4]

### Static assertions and layout queries
`static_assert(condition, "message");` is a module item or block statement. `condition` is a section-5 constant
`bool` expression; failure or non-constant -> E0835 with the message. `std::memory::size_of<T>()`,
`align_of<T>()` and `offset_of<T>(.field.path)` are compile-time `usize` constants (explicit import per the Arrays
amendment), valid in array lengths and `static_assert`. `offset_of` respects field privacy and never goes through
references or pointers (E0834). [T7: C11 `_Static_assert` shape; T13]

## 1. Freestanding targets and runtime hooks (gap 1)

Problem: the spec promises freestanding programs (§2 M7, §8 l.314, §16 l.619) and a global-allocator declaration
(l.194) but defines no target, entry, hook syntax or codegen knobs. CPU and PIC are hard-coded in the backend.

Rules:
1. Profiles (TARGETS.md rows): `none-x64` (os `none`, ELF), `none-arm64` (ELF), `none-riscv64` (rv64gc, ELF),
   `uefi-x64` (os `uefi`, PE32+, ABI `efiapi`). Family `freestanding` = os `none` + `uefi`. A profile counts as
   supported only after its QEMU (OVMF for UEFI) execution tests pass; before that `capabilities` reports it
   codegen-only. [T6]
2. Target configuration keys: manifest `[target.<profile>]` plus matching `cruxc` flags. Keys: `cpu`, `features`,
   `red_zone` (x86-64), `float` (`hard` | `soft`), `code_model` (LLVM names valid for the arch), `relocation`
   (`pic` | `pie` | `static`), `linker_script` (§2).
   - Hosted defaults stay as today.
   - `none-*` defaults are kernel-safe: `float = "soft"` (no FP or vector registers touched), red zone off,
     `relocation = "static"`, `code_model = "small"`.
   - Invalid combinations -> E0816: soft float with a float or vector `target_feature`, `kernel` code model off
     x86-64, a linker script on COFF/Mach-O, or objects with different `float` in one link. [T1: ABI mismatch is UB]
   - All keys are part of target identity, so they enter cache keys and interface hashes. [T9]
3. Freestanding programs link no CRT and no OS layer. Importing an OS-dependent std module -> E0813, naming the
   module and its spec §16 layer. Compiler helpers (soft float, 128-bit, `memcpy`/`memset`/`memmove`) come from
   the toolchain's shipped compiler-rt builtins and need no flags (same rule as spec l.158). [T2, T7]
4. Runtime hooks are functions annotated `@runtime::entry`, `@runtime::panic`, `@runtime::allocate`,
   `@runtime::deallocate` or `@runtime::reallocate`.
   - Only the root package of an executable may define hooks. A library defining one -> E0810. [T11]
   - At most one hook per role per program. Each module interface lists its hooks and the driver checks the union
     in O(modules). [T9]
   - Signatures (E0811):
     - entry: any `export <abi> fn` whose parameters the boot protocol dictates; result `never` on `none-*`, and a
       status integer is allowed on UEFI.
     - panic: `fn(info: &std::panic::PanicInfo): never`. `PanicInfo` carries code, message, file, line, column.
     - allocate: `fn(size: usize, align: usize): u8*?`.
     - deallocate: `fn(pointer: u8*, size: usize, align: usize)`.
     - reallocate (optional; the default is allocate + copy + free):
       `fn(pointer: u8*, old_size: usize, align: usize, new_size: usize): u8*?`.
     - allocate and deallocate come as a pair.
   - Hosted programs keep today's defaults (print + abort, malloc). A hosted executable may override `panic` and
     the allocator pair (crash reporters, game allocators). `@runtime::entry` on a hosted target -> E0812.
   - Freestanding executables: no `@runtime::entry`, or a `fn main` -> E0812. Using `new` without allocator hooks
     -> E0814 (spec l.194, now with a code). No panic hook -> E0811.
   - Panic semantics (spec l.314): the hook runs once. A panic inside the hook executes the target trap
     instruction and never re-enters the hook. A null from the allocator -> `P0005` through the panic hook, while
     `try_` APIs return `AllocError`.
   - Embeddable libraries for C hosts receive hooks as C symbols (`crux_rt_*`, names fixed by the R6
     embeddable-library design). The host defines them, or the linked hosted runtime supplies them. Nothing is
     registered at load time. [T11]
5. Stack probes stay on (Arrays amendment "Stack exhaustion"). On freestanding targets the program sets up guard
   pages; this is documented, not silently dropped. [T2]

```c
@runtime::entry
export C fn kernel_main(boot: BootInfo*): never {
    serial::init();
    scheduler::run();
}

@runtime::panic
fn on_panic(info: &PanicInfo): never {
    serial::write_line(info.message);
    cpu::halt_forever();
}

@runtime::allocate
fn heap_allocate(size: usize, align: usize): u8*? {
    return HEAP.allocate(size, align);
}

@runtime::deallocate
fn heap_free(pointer: u8*, size: usize, align: usize) {
    HEAP.free(pointer, size, align);
}
```

Safety: hooks are trusted code. The allocator promises memory that is valid and unaliased for `size`/`align` until
it is freed, and the compiler cannot check that. `crux api` lists trusted items (hooks, `unsafe` blocks, asm,
`@link` directives) for review. Hook bodies use ordinary `unsafe` blocks for raw work. [T1]
Build speed: knobs add one cache-key dimension; hook bookkeeping is O(1) per module. [T9]
Deferred: hosted custom entry and no-CRT hosted executables; 32-bit and Cortex-M targets; hosted `linux-riscv64`;
`relocation = "pie"` on `none-*` (allowed only after a relocating-loader test).

## 2. Codegen control (gap 2)

Problem: there is no inline asm, no naked function, no non-default calling convention, no sections, weak symbols,
source visibility or linker scripts. CI:46 pushes conventions and visibility into configuration only.

Rules:
1. ABI names. The `C` slot of `extern C`, `export C` and `extern C fn(...)` types accepts an ABI name: `C` (target
   default), `sysv64`, `win64`, `efiapi`, `vectorcall`, `interrupt`.
   - A name the target does not support -> E0608 (CI registry).
   - `stdcall`, `fastcall` and `thiscall` exist only on 32-bit x86 -> E0608 with the note "on x86-64 this is C".
     The header importer maps them to `C`.
   - The ABI is part of function-pointer type identity. [T2, T13]
2. `extern <abi> fn name(...) { body }` (with a body) defines a Crux function with that ABI. It keeps ordinary Crux
   visibility, gets a mangled name and is not exported; this is CI:194's "local C-ABI-only functions". Without a
   body it stays an import, and `export <abi> fn` defines and exports. [T7: reuses existing syntax]
3. `interrupt` (x86-64 `x86_intrcc`, riscv64 interrupt attribute; aarch64 -> E0608, use a vector table in asm):
   - Definitions only.
   - x86-64 signature: `(frame: &InterruptFrame)` or `(frame: &InterruptFrame, code: u64)`.
   - Bodies are compiled general-registers-only.
   - Calling one from Crux, or float/vector use in the body -> E0824. [T1]
4. Link directives on functions, statics and exported storage: `@link::section("name")`, `@link::weak`,
   `@link::visibility("hidden" | "default" | "protected")`, `@link::name("symbol")`, `@link::used`.
   - Section names are validated per object format: COFF `name$suffix` grouping, Mach-O `segment,section`.
     `protected` is ELF only. Violations -> E0825.
   - `@link::name` is allowed only on `export`/`extern` items. Final-name collisions -> E0611.
   - A weak definition is `export` + `@link::weak`.
   - A weak import is `extern <abi> fn` + `@link::weak`; the name then has type `(extern <abi> fn(...))?` and must
     be checked before a call. [T1: an absent symbol is a null, never a jump to zero]
5. CI:46 is amended: source directives are allowed. Binding/export configuration may still set them in bulk, and
   generated bindings spell them as source. A conflict between source and configuration -> E0803. [T2]
6. Inline asm. `asm(...)` is a statement inside `unsafe` (E0821 outside). It is also a module-level item (global
   asm, `sym`/`const` operands only).
   - Arguments: template string literals (joined with newlines), then operands, then optional `options(...)`.
   - Operands: `in(class) expr`, `out(class) place`, `inout(class) place`, `lateout(class) place`, `sym path`,
     `const expr`, and `clobber_abi("C")`. Operands may be named (`top: sym STACK_TOP`).
   - Classes: x86-64 `reg`, `reg_byte`, `xmm`, `ymm`, `zmm`, `kreg`; aarch64 `reg`, `vreg`; riscv64 `reg`, `freg`,
     `vreg`; or explicit registers such as `"eax"`.
   - Options: `pure`, `nomem`, `readonly`, `nostack`, `preserves_flags`, `noreturn`, `att_syntax`. x86 defaults to
     Intel syntax.
   - Placeholders are `{0}` or `{name}`. An unknown or unused operand, a type/class mismatch or a bad option
     combination -> E0822 at check time. [T4]
   - Assembler errors come from LLVM at codegen and are mapped back through `!srcloc` to E0822 with the asm span,
     never an internal compiler error. [T2]
   - Without `nomem`/`readonly`, asm is a full compiler memory barrier. `out` places may be deferred-initialized.
   - Not a macro: fixed grammar, typed operands. [T5]
7. `@codegen::naked`: the body is exactly one `asm(...)` with `options(noreturn)`. There is no prologue, and
   parameters are reachable only as ABI registers in the template (E0823). [T8]
8. Linker inputs: `linker_script` (§1 key) passes `-T` to lld for ELF only (other formats -> E0816). Linker
   scripts and an explicit `link_args` list are honored only from the root package manifest; a dependency
   declaring them -> PKG0011. [security: dependencies cannot inject linker inputs]

```c
fn read_tsc(): u64 {
    var low: u32 = 0;
    var high: u32 = 0;
    unsafe {
        asm("rdtsc", out("eax") low, out("edx") high, options(nomem, nostack));
    }
    return (high as u64) << 32 | (low as u64);
}

@link::section(".text.boot")
@codegen::naked
export C fn _start(): never {
    unsafe {
        asm("lea rsp, [rip + {top}]", "call {main}", "ud2",
            top: sym BOOT_STACK_TOP, main: sym kernel_main, options(noreturn));
    }
}

type EfiOutputString = extern efiapi fn(this: TextOutput*, text: const u16*): usize;

@link::weak
extern C fn vendor_optional_hook(code: c_int);
```

Safety: asm and naked bodies are unsafe-only. Link directives are safe to write but are listed as trusted items,
since symbol interposition can break invariants. [T1]
Build speed: asm templates are parsed once in the frontend for placeholders and assembled by in-process LLVM with
no external assembler. Conventions and directives are per function. [T9]
Deferred: `preserve_most`/`preserve_all`/`preserve_none`, `asm goto`, weak data imports, symbol versioning, ifunc
(runtime dispatch lives in §5).

## 3. Raw memory (gap 3)

Problem: §15 (l.590-606) names raw pointers and volatile memory but defines no pointer arithmetic, provenance,
integer/pointer conversion, volatile or unaligned access, general bitcast, `offset_of` or uninitialized memory.

Rules:
1. Pointer types: `T*` is a non-null raw pointer to a mutable pointee, `const T*` to a read-only pointee (CI §4),
   `T*?` nullable with the null representation. They are copyable and not lifetime-tracked (spec l.602).
2. Making pointers is safe: `&raw place` -> `const T*`, `&raw mut place` -> `T*` (needs a mutable place). No
   reference is created, so packed fields (§6), `Uninit<T>` contents and places under a live loan can be
   addressed. `&raw *r` takes a reference's address. A non-place operand -> E0836. [T1: references keep their
   validity invariant]
3. Unsafe operations (E0830 outside `unsafe`):
   - `*p` as a place.
   - `p.add(n)`, `p.sub(n)`, `p.offset(n: isize)`: the result stays within or one past the same allocation;
     lowered as `getelementptr inbounds`.
   - `p.diff(origin): isize` (same allocation).
   - `p.read()` (bitwise move-out), `p.write(v)` (no destructor runs on the old value), `read_unaligned`,
     `write_unaligned`, `read_volatile`, `write_volatile`.
   - `memory::copy` (memmove), `memory::copy_nonoverlapping` (memcpy), `memory::set_bytes`, `p.drop_in_place()`.
   - `memory::with_exposed_provenance<T>(addr)` and `memory::without_provenance<T>(addr)`: integer-to-pointer is
     unsafe per spec l.602.
   - `memory::transmute<U>(v)` and `u.assume_init()`.
4. Safe operations:
   - `p.wrapping_add/wrapping_sub/wrapping_offset` (no `inbounds`), `p.cast<U>()`.
   - `p.addr(): usize` (no expose), `p.with_addr(a)` (keeps `p`'s provenance, lowered as GEP from `p`),
     `p.expose_provenance(): usize` (ptrtoint, exposes the allocation).
   - Pointer `==`, `!=` and `<` compare addresses. `memory::forget(v)` (a leak is allowed by §1.3).
   - Only for `Plain` types: `memory::bitcast<U>(v)`, `bytes_of(&v): Slice<u8>`,
     `bytes_of_mut(&mut v): SliceMut<u8>`, `zeroed<T>()`, and `read_from<T>(bytes: Slice<u8>, offset: usize): T`
     (bounds-checked unaligned copy, `P0006`).
5. Provenance model, strict with explicit expose:
   - Every pointer carries the provenance of the allocation it came from. Arithmetic and `with_addr` keep it;
     `addr()` drops it. Access outside that allocation is UB, which only unsafe code can reach.
   - `with_exposed_provenance(addr)` may access any previously exposed allocation, or memory outside every
     Crux-visible allocation (MMIO, firmware tables).
   - Rationale: this matches LLVM semantics (GEP-based alias analysis stays valid on the common path and
     `inttoptr` appears only where asked), carries over to capability hardware (CHERI), and covers kernels and
     MMIO with one explicit call. [T8, T13, T1]
6. Volatile:
   - A scalar, pointer or `Simd` access that the target can perform natively is exactly one access of that width.
     It is never merged, split or elided, and never reordered against other volatile accesses.
   - Other `Plain` aggregates become a sequence of accesses; order and tearing are unspecified.
   - Volatile is not atomic and gives no inter-thread ordering (§7). [T13]
7. `Plain` is a compiler-inferred property published in the interface, like copy eligibility (spec l.169).
   - Plain: integers, floats, `f16`/`bf16`, `Simd` of Plain, arrays of Plain, `distinct` over Plain, and structs
     whose fields are all Plain with no padding bytes and no destructor.
   - Not Plain: `bool`, enums, pointers, references, owners, optionals, views.
   - Every bit pattern of a Plain type is a valid value, which is what makes the byte-level operations safe.
   - Size mismatch in `bitcast`/`transmute` -> E0831; a safe byte operation on a non-Plain type -> E0832. [T1]
8. `std::memory::Uninit<T>` has no destructor and the size and alignment of `T`. API: `Uninit<T>.new()`,
   `.as_ptr()`, `.as_mut_ptr()`, `.write(v)` (safe, never drops), and unsafe `.assume_init(): T`.
   `Uninit<T[N]>` gives placement initialization of large arrays without a temporary. [T13]
9. Unsafe checks (`--unsafe-checks`; on in dev, opt-in in release) cover alignment of `*p`/`read`/`write`, address
   overflow in `add`/`offset`, overlap in `copy_nonoverlapping`, and address zero from integer-to-pointer. A
   failure -> `P0008 unsafe precondition violated` with its location. The checks fire only on UB, so a correct
   program behaves the same with them on or off. [T3]
10. There are no pointer operators. `p + n` and `p[i]` -> E0830 with the note "use `p.add(n)`". [T7: one spelling,
    element-scaled, visibly unsafe]

```c
import std::memory;

const UART0: usize = 0x0900_0000;

fn uart_put(byte: u8) {
    unsafe {
        let data = memory::with_exposed_provenance<u32>(UART0);
        data.write_volatile(byte);
    }
}

c struct Header {
    magic: u32;
    count: u32;
}
static_assert(memory::size_of<Header>() == 8, "Header is the on-disk layout");

fn parse_header(bytes: Slice<u8>): Header {
    return memory::read_from<Header>(bytes, 0);
}
```

Build speed: every rule is local and adds no new analysis pass. [T4, T9]
Deferred: `NonNull`-style std wrappers and a `Volatile<T>` register type (std, after this phase); allocation APIs
(R5); an executable provenance model or interpreter (may grow from the R4 reference model).

## 4. Debug info and sanitizers (gap 4)

Problem: Crux programs get no debug info (IMPLEMENTATION.md:46; fast-builds.md:373 out of scope), so error traces
(spec l.312), panics and debuggers have no source mapping. There is also no sanitizer or fuzzing support for Crux
code, although std must be fuzzed (T12).

Rules:
1. Levels are `none` | `lines` | `full`, set per profile by manifest `debug` or `--debug=<level>`. Defaults: dev
   `full`, release `none`. Formats: CodeView + PDB on Windows (lld-link), DWARF 5 on ELF and Mach-O.
2. Debug info never changes generated code. Gate: `.text` is byte-identical with and without debug info at O0
   and O2. [T3, T8]
3. `full` covers every function, inlined scope, parameter and local (including aggregates in memory), and these
   types: scalars, `i128`, structs, enums (DWARF variant parts, CodeView union + tag), optionals, results, arrays,
   views, `own T`, references, raw pointers, aliases, `distinct`, `Simd`. Generated checks map to the checked
   operation, cleanup and `defer` map to the scope end, and panic calls map to the failing site.
4. Paths are module-relative with a compilation directory. `--remap-path-prefix` keeps rebuilds byte-identical.
   [T9]
5. The toolchain ships debugger support: `crux.natvis` (embedded into PDBs) and LLDB/GDB formatters for views,
   optionals, results, enums and `own T`.
6. Rule for every later phase: a lowering feature is done only with its debug info and a scripted debugger test.
   [T6]
7. Programs record raw return addresses plus a module build id. Symbolization happens out of process in `crux`
   (`crux run`, `crux test`, `crux symbolize`), never through debug libraries loaded at run time (R6 lesson: no
   load-time dbghelp). The symbolizer reads untrusted binaries, so it is either bounded and fuzzed or delegated
   to a shipped `llvm-symbolizer` (design-doc call). [T11, security]
8. Sanitizers for Crux programs and the Crux runtime:
   - `--sanitize=address` on Windows and Linux.
   - `--sanitize=fuzzer` (SanitizerCoverage + libFuzzer) with `crux fuzz <target>`. A target is
     `export C fn LLVMFuzzerTestOneInput(data: const u8*, size: usize): c_int` or a std wrapper.
   - `--sanitize=thread` arrives with threads (R8).
   - Sanitized builds use their own cache keys and runtime variants.
   - The Crux-side UB checks are §3 rule 9, so there is no separate UBSan mode. [T7]
9. Budgets (fast-builds.md:373's debug row lands here, not in P2), on the 100k-line generated project: a `full`
   one-body-edit rebuild (codegen + link) is at most 1.3x the `none` time, and a cold build at most 1.5x. A miss
   needs a named cause.
   - Debug info is emitted per CGU, so P1c caching keeps working.
   - Type deduplication happens at link time (lld `/DEBUG:GHASH`, or split DWARF on ELF if measured faster). [T9]

Diagnostics: bad flag combinations -> E0005; a sanitizer the target does not support -> E0816.
Deferred: MSan (needs an instrumented libc), source-based coverage reports, hot-patchable debug builds (P2),
validated Mach-O debugging until macOS execution.

## 5. SIMD and numeric hardware (gap 5)

Problem: SIMD exists only as a roadmap line. There are no half floats, no target features or runtime dispatch, no
bit intrinsics, and bitwise operators have no operator interfaces (spec l.427-441).

Rules:
1. `std::simd::Simd<T, const N: usize>`: `T` is an integer, float, `f16` or `bf16` type, and `N >= 1` (otherwise
   E0850). Primitive aliases need no import: `TxN` for every element type where N times the element bits is 64,
   128, 256 or 512 (`f32x4`, `u8x16`, `i64x8`, ...). Size and alignment follow the target data layout of
   `<N x T>`. Non-power-of-two `N` is allowed. [T10]
2. Construction and access:
   - Expected-type array literal (`let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`), `splat(x)`, `from_array`, `to_array`.
   - Bounds-checked unaligned `Simd.load(slice, index)` and `.store(slice_mut, index)`.
   - Lane read/write `v[i]`: checked, and a constant index is checked at compile time.
3. Operators are lane-wise and keep scalar semantics per lane:
   - Integer `+ - * / %` and negation trap on any lane (P0001/P0002); `+% -% *%` wrap.
   - Floats are IEEE with no fast-math.
   - `& | ^ ~ << >>` work per lane, with per-lane shift-count checks (P0003).
   - Vectors implement neither `Eq` nor `Order`. Comparisons are methods `lanes_eq/ne/lt/le/gt/ge` that return a
     same-width integer lane mask (all ones or zero). Masks are used with `select(mask, a, b)`, `mask.any()` and
     `mask.all()`. [T3, T7: no separate mask type]
4. Methods:
   - Math: `min`, `max`, `abs`, `sqrt`, `floor`, `ceil`, `round`, `trunc`, and `mul_add` (fused, explicit).
   - Reductions: `reduce_add`, `reduce_min`, `reduce_max`, `reduce_and`, `reduce_or`, `reduce_xor`. Float
     `reduce_add` is ordered; `reduce_add_unordered` is the explicit fast form. [T8]
   - `shuffle(a, b, [indices])` takes a constant index array (E0852 otherwise).
   - Lane conversions use `as` semantics and are checked.
5. `f16` (IEEE binary16) and `bf16` are primitive types with literals by expected type.
   - Arithmetic is correctly rounded (computed in f32 and rounded, which is exact for `+ - * /` and `sqrt`).
   - `as` follows section 5.
   - C ABI: `_Float16` / `__bf16` where the target ABI defines them, else E0609.
   - Shipped runtime helpers cover targets without native support. [T13]
6. Bit intrinsics: safe, constant-foldable, compiler-known methods on every integer type.
   - `count_ones`, `count_zeros`, `leading_zeros`, `trailing_zeros` (the bit width for zero).
   - `rotate_left/right(n: u32)`, with `n` taken modulo the width.
   - `swap_bytes`, `reverse_bits`, `to_be`, `to_le`, `from_be`, `from_le`.
   - `to_le_bytes/to_be_bytes/to_ne_bytes(): u8[N]` and `from_*_bytes`.
   - `is_power_of_two`, and `next_power_of_two` (P0001 on overflow). [T12: conformance vs C builtins]
7. Target features: `@codegen::target_feature("avx2", "fma")` compiles a function with those LLVM per-arch
   features (unknown name -> E0802). Calling it, or taking its address, is safe only where the features are known:
   - inside a function with a superset of the features;
   - when the profile baseline (`cpu`/`features`) includes them;
   - inside the then-block of `if (arch::has_feature("avx2") && ...)`, a flow-local guard with literal names.
   Anywhere else the call needs `unsafe` (the caller asserts CPU support), and E0851 lists these options. [T1, T4]
8. `std::arch::has_feature("name"): bool` detects features at run time:
   - x86 `cpuid` + `xgetbv`, Linux `getauxval(AT_HWCAP*)`, Windows `IsProcessorFeaturePresent`, macOS `sysctl`.
   - Freestanding: x86 `cpuid`; aarch64 ID registers only at EL1, else E0813.
   - Results go into a lazily filled atomic static (§7), with no constructor and one load per check after first
     use. [T11, T8]
9. Vendor intrinsics: `std::arch::x86_64` and `std::arch::aarch64` use exact vendor names and semantics
   (`_mm256_add_ps`, `vaddq_f32`).
   - They are generated from vendor data, and each is tagged with its feature.
   - Vendor vector types (`M128`, `M128i`, `M256`, ...) are `distinct` over `Simd` and convert with `bitcast`.
   - Pointer-taking intrinsics are unsafe.
   - They lower straight to LLVM intrinsics with no Crux bodies. Conformance = differential tests against clang's
     headers. [T12, T9]
10. Operator interfaces (additions to the spec §11 table): `&` `|` `^` -> `BitAnd`, `BitOr`, `BitXor`; `<<` `>>` ->
    `Shl<Rhs = Self>`, `Shr<Rhs = Self>`; unary `~` -> `BitNot`. All have an associated `Output` and follow the
    table's rules (no `fails`, may trap). `+% -% *%` stay non-overloadable (spec l.157).
11. A function compiled with features is not inlined into a caller without them (LLVM rule). This is documented
    and measured in the H7 kernels. [T8, T13]

```c
import std::arch;

@codegen::target_feature("avx2", "fma")
fn dot_avx2(a: Slice<f32>, b: Slice<f32>): f32 {
    // f32x8 lanes, mul_add, ordered reduce
}

pub fn dot(a: Slice<f32>, b: Slice<f32>): f32 {
    if (arch::has_feature("avx2") && arch::has_feature("fma")) {
        return dot_avx2(a, b);
    }
    return dot_scalar(a, b);
}
```

Build speed: `Simd<T, N>` instantiations are cached like other generics (P2), and vendor intrinsics have no bodies
to compile. [T9]
Deferred: scalable vectors (SVE, RVV), automatic multiversioning (`target_clones`), fast-math scopes (G math
library decides), `f128`, x87 `long double`.

## 6. Layout control (gap 6)

Problem: alignment, packing and bitfields are excluded (spec l.574, CI:22, CI:180), and nothing checks a struct
against a GPU buffer layout.

Rules:
1. `@layout::align(N)` on structs, fields and statics raises alignment to `N` (a constant power of two, else E0802)
   and never lowers it; size rounds up to the alignment. It works on native structs, `c struct` (same as
   `_Alignas`) and `c union`.
2. `@layout::packed` / `@layout::packed(N)` on structs caps field alignment at 1 / `N`. On `c struct` it follows
   the target's C `packed` / `#pragma pack(N)` rule exactly.
   - Packed fields must be cleanup-free (E0833).
   - Reading or writing a field by value is safe; the compiler emits unaligned accesses.
   - `&`/`&mut` (including implicit receiver borrows) to a field whose natural alignment exceeds its packed
     alignment -> E0833. Use `&raw` or copy the field out. [T1]
3. `@layout::bits(W)` on an integer, `bool` (W = 1) or `c enum` field declares a bitfield.
   - In `c struct` the target C ABI decides allocation (MSVC vs Itanium rules, verified against clang). Native
     structs keep implementation-defined layout (spec l.151).
   - Reads zero- or sign-extend. Writing a value that does not fit in W bits traps (P0004; a constant -> E0842).
     [T3, T5: no silent truncation]
   - No `&`, `&mut` or `&raw` to a bitfield (E0833). `W = 0` or W wider than the type -> E0842.
4. Exact layouts use `c struct` with explicit padding fields (`_reserved: u8[12]`) plus `static_assert` on
   `size_of`/`offset_of` (§0). There is no per-field offset attribute. [T7]
5. `distinct D: T` has the size, alignment and call ABI of `T`, so it can serve as an FFI handle type. [T13]
6. `@layout::gpu("std140" | "std430" | "scalar" | "hlsl_cbuffer")` on a `c struct` checks every field offset, the
   struct size and array strides against the Vulkan "Offset and Stride Assignment" rules or HLSL constant-buffer
   packing.
   - A mismatch -> E0841, naming the field, its actual and required offset, and the fix (a padding field or
     `@layout::align`).
   - It only checks and never inserts padding. Shader compilation stays out of scope (spec l.627). [T7, T8]
7. CI amendments (CI:22, CI:180):
   - Packed, aligned and bitfield records can be defined directly and imported by the header tool, passed by value
     per the target C ABI, with clang record layout as the oracle.
   - Flexible array members stay E0607.
   - Generated headers emit the matching attributes plus `_Static_assert(offsetof(...))` lines, and the ABI
     manifest records alignment, packing and bit offsets.

```c
@layout::gpu("std430")
c struct Light {
    position: f32[3];
    radius: f32;
    @layout::align(16) color: f32[3];
    intensity: f32;
}

c struct PageEntry {
    @layout::bits(1) present: u64;
    @layout::bits(1) writable: u64;
    @layout::bits(10) flags: u64;
    @layout::bits(40) frame: u64;
    @layout::bits(12) high: u64;
}
static_assert(memory::size_of<PageEntry>() == 8, "x86-64 page table entry");
```

Build speed: layout is already computed per type, and the GPU check is O(fields). [T9]
Deferred: explicit tag types for native enums, exact bit layout in native structs.

## 7. Atomics, memory model and statics (gap 7)

Problem: atomics and the memory model are tied to threads (spec §12 l.512-514, R8). Kernels, ISRs, lock-free
allocators and Rhift need them earlier, and `static` (spec l.98) waits for the same milestone.

Rules:
1. The model is the C11/C++20 memory model as LLVM implements it.
   - Orderings (`std::atomic::MemoryOrder`): `relaxed`, `acquire`, `release`, `acq_rel`, `seq_cst`; no `consume`.
   - A data race (two unordered accesses to one location, at least one a write, not both atomic) is UB that safe
     code cannot reach (§1.1, enforced by `Share`/`Transfer`). Mixed-size or mixed atomic/non-atomic access is
     unsafe-only UB. [T1]
   - This answers the §12 gate: happens-before comes from release/acquire pairs and fences, publication from
     constant-initialized statics, and thread join/exit edges are added with R8.
2. `Atomic<T>` exists for `bool`, `u8`-`u64`, `i8`-`i64`, `usize`, `isize`, `T*` and `T*?`, plus `u128`/`i128`
   where the target has a lock-free 16-byte CAS (x86-64 `cx16`, aarch64).
   - Only lock-free atomics exist. Any other width -> E0860, naming the target and the missing feature. [T2]
   - `Atomic<T>.is_lock_free()` is a constant query (spec l.514).
   - No OS dependency: `std::atomic` sits in the allocation-free layer and is safe in ISRs and signal handlers.
3. Layout is that of `T`, with alignment raised to the size; this equals C `_Atomic T` for lock-free `T`. CI:23 and
   CI:83 are amended: C atomics import as `Atomic<T>`. [T13]
4. Operations (all take `&self`): `load()`, `store(v)`, `swap(v)`, `compare_exchange(expected, desired): T fails T`,
   `compare_exchange_weak`, `fetch_add_wrapping`, `fetch_sub_wrapping`, `fetch_and`, `fetch_or`, `fetch_xor`,
   `fetch_nand`, `fetch_min`, `fetch_max`.
   - The plain forms are `seq_cst` (spec l.514's default).
   - The C11-style `*_explicit` forms take orderings: `load_explicit(.acquire)`,
     `compare_exchange_explicit(e, d, .acq_rel, .acquire)`.
   - Orderings are constant expressions; an invalid or non-constant one -> E0861. [T4]
   - RMW arithmetic says `wrapping` because hardware wraps and §5 forbids silent wrap. A checked atomic add is a std
     CAS loop. [T3, T5]
5. `std::atomic::fence(order)` and `compiler_fence(order)` (an ISR/signal fence that emits no instruction).
6. `std::memory::InteriorMut<T>` is the only way to mutate through `&`. `Atomic<T>` and later `Cell`/`Mutex`
   build on it. A parameter or reference whose type contains it never gets `readonly` or `noalias` (this extends
   IMPLEMENTATION.md:96). [T8]
7. `Share` and `Transfer` (spec l.465 "share-safe" / "transfer-safe") are compiler-inferred structural properties
   published in interfaces.
   - Types containing raw pointers or `InteriorMut` have neither, unless they declare
     `unsafe impl Share for T {}` with a `///` invariant comment (E0863 if missing).
   - `Atomic<T>` is both `Share` and `Transfer`. [T1, T4]
8. `static NAME: T = const_expr;` (spec l.98) lands with atomics.
   - `T` must be `Share` and the initializer constant (E0862).
   - `Atomic.new` is a compiler-known constant initializer until `const fn` exists.
   - Statics are emitted as initialized data, with no constructors and no exit-time destructors. Gate:
     `.init_array` and `.CRT$XC*` are empty. [T11]
   - `@layout::align` and the `@link::` directives apply. There is still no `static mut`.
9. Volatile is not atomic (§3 rule 6). MMIO uses volatile; synchronization between contexts uses atomics + fences.

```c
import std::atomic::Atomic;

@layout::align(64)
static TICKS: Atomic<u64> = Atomic.new(0);

extern interrupt fn on_timer(frame: &InterruptFrame) {
    TICKS.fetch_add_wrapping(1);
}

pub fn ticks(): u64 {
    return TICKS.load_explicit(.relaxed);
}
```

Build speed: the properties are structural per type and cached in interfaces. [T4, T9]
Deferred to R8: threads, mutex, `Once<T>`, `MainThread<T>`, `thread_local static`, wait/notify, TSan. Also
deferred: float atomics (std CAS loop), a loom-style model checker.

## 8. Native-app interop and build configuration (gap 8)

Problem: there is no dynamic loading API (CI:48), no COM or Objective-C path, C varargs are deferred (spec l.586,
CI:23), and conditions are AND-only over three predicates (spec l.625-627, TARGETS.md:28-33) with no CPU-feature,
profile or package-feature selection.

### 8.1 Conditions
1. Combinators `@target::any(...)`, `@target::all(...)` and `@target::not(...)` take nested bare predicates, for
   example `@target::not(os("windows"))` and `@target::any(os("linux"), os("macos"))`. Stacked annotations still
   AND.
2. Predicates:
   - `os` gains `none` and `uefi`; `arch` gains `riscv64`; `family` gains `freestanding`.
   - New: `abi`, `env`, `endian("little" | "big")`, `pointer_width("64")`.
   - `feature("avx2")` tests the features the target configuration enables statically (§1 rule 2). It is not
     runtime detection (§5 rule 8).
3. `@build::profile("dev" | "release" | <custom>)` and `@build::feature("name")`. Profile-dependent code is the
   user's explicit choice; the compiler changes no semantics, so §1.4 holds. [T3]
4. Package features:
   - Manifest `[features]` has `default = [...]` and entries like `name = ["dep/feature", ...]`.
   - The project tool unifies features per package across the graph, records the set in `crux.lock`, and feature
     sets enter cache keys.
   - Features are additive: a `pub` item gated by `not(feature(...))`, or an undeclared feature name -> E0804.
   - Feature tables are bounded at the manifest parse boundary. [T2, security]
5. Conditions attach to imports, declarations and now block statements (`@target::os("windows") { ... }`).
   Inactive blocks are parsed and then skipped before resolution (TARGETS.md:31). Fields, variants and expressions
   stay E0122.
6. E0120-E0123 cover the extended grammar.

### 8.2 C variadic imports
`extern C fn printf(format: const c_char*, ...): c_int;` declares a variadic import. `...` is allowed only on
imports; definitions -> E0871. Each variadic argument must already have its C default-promoted type (`c_int` or
wider integers, `f64`, raw pointers). `f32`, `bool`, 8/16-bit integers and aggregates -> E0870, with the explicit
`as` fix. [T5: no implicit promotion] Lowering follows each target's variadic ABI (Apple arm64 passes variadics on
the stack) and is tested per target. [T6]

### 8.3 Dynamic libraries (`std::dylib`)
- `unsafe fn Library.open(path: PathView): Library fails DylibError`. It is unsafe because loading runs foreign
  initializers. Lookup uses the exact path or system directories only, never the current directory (Windows
  `LoadLibraryExW` with `LOAD_LIBRARY_SEARCH_*`, as in fast-builds.md:163). [security]
- `unsafe fn Library.symbol<F>(self: &Library, name: StringView): Symbol<F> fails DylibError from self`. `F` must
  be an `extern <abi> fn` type or a raw pointer type (E0872). A `Symbol` borrows its library, so the library cannot
  be dropped (closed) while a symbol is live. [T1 via loans]
- Copying the raw pointer out of a `Symbol` is the caller's obligation (CI:200). Dropping a `Library` closes it.
  Hot reload (G) builds on this API.

### 8.4 COM (Windows)
There is no new syntax. [T7]
- COM interfaces are `c struct` vtables of `extern C fn` pointers (`stdcall` is C on x64).
- The binding tool gets a COM mode that generates interfaces, IIDs and typed method wrappers from SDK headers
  (`d3d12.h`, `dxgi.h`, ...).
- `std::win::com::Com<T>` owns one reference: `clone()` = AddRef, drop = Release, and
  `cast<U>(): Com<U> fails HResult` = QueryInterface. HRESULT failures map to `fails`. [T5: explicit refcount,
  spec §1.7]
- Crux objects implement COM interfaces through static vtables of `extern C fn` definitions (§2 rule 2).

### 8.5 Objective-C (macOS)
`std::objc` provides:
- `Class.get(name)`.
- Selectors registered lazily and cached in atomic statics (no load-time registration). [T11]
- Typed message sends, generated per selector by the binding tool from ObjC headers: the exact `objc_msgSend` cast
  for each signature, with `_stret` forms on x86-64.
- `Id<T>` with explicit retain/release (no ARC). [T5]
- `objc::autorelease_pool(...)`, and class definitions whose methods are `extern C fn` implementations.
- Blocks per Apple's Block ABI: `objc::Block<F>` built from a non-capturing function or an `own Fn` closure (a heap
  block with copy/dispose helpers).

None of this is claimed before macOS execution tests (spec M7). [T6]

Build speed: generated binding modules are large but compile once per toolchain/SDK and are cached per CGU.
Conditions remain a filter that runs before resolution. [T9]
Deferred: defining C variadic functions, `va_list` pass-through (`vprintf`), WinRT, Swift interop, C++ interop
(never automatic; use C shims).

## 9. Diagnostics

New stable codes (range E08xx was unused; envelope schema 1.0 unchanged):

| Code | Meaning |
| --- | --- |
| E0801 | Unknown built-in annotation in a reserved namespace, or invalid attachment |
| E0802 | Invalid built-in annotation argument (type, value, power of two, feature name) |
| E0803 | Repeated or conflicting directive (including source vs binding configuration) |
| E0804 | Undeclared package feature, or non-additive feature gating of a `pub` item |
| E0810 | Runtime hook outside an executable's root package, or defined twice |
| E0811 | Runtime hook signature wrong, allocator pair incomplete, or freestanding program has no panic hook |
| E0812 | Entry error: freestanding without `@runtime::entry`, `fn main` on freestanding, entry hook on hosted |
| E0813 | Facility requires a hosted target or a privilege level the target lacks |
| E0814 | `new` on a freestanding target without allocator hooks |
| E0815 | `never` function can return |
| E0816 | Invalid target configuration (knob combination, mixed float ABI, sanitizer, linker script format) |
| E0821 | Inline asm outside `unsafe` |
| E0822 | Inline asm template, operand, option or assembler error |
| E0823 | Invalid naked function |
| E0824 | Invalid interrupt function signature or use |
| E0825 | Link directive invalid for the item kind or object format |
| E0830 | Raw-memory operation requires `unsafe`, or pointer operator used |
| E0831 | `bitcast` / `transmute` size mismatch |
| E0832 | Safe byte-level operation on a non-`Plain` type |
| E0833 | Reference to an under-aligned packed field or a bitfield; packed field with cleanup |
| E0834 | Invalid `offset_of` path |
| E0835 | `static_assert` failed or condition not constant |
| E0836 | `&raw` operand is not a place |
| E0841 | GPU buffer layout rule violated |
| E0842 | Invalid bitfield width, type or constant value |
| E0850 | Invalid SIMD element type or lane count |
| E0851 | Target-feature function used outside a context that enables its features |
| E0852 | Shuffle index not constant or out of range |
| E0860 | Atomic type not lock-free on the target |
| E0861 | Invalid or non-constant memory order |
| E0862 | `static` type not `Share` or initializer not constant |
| E0863 | `Share` / `Transfer` violation, or `unsafe impl` without an invariant comment |
| E0870 | Variadic argument without its C-promoted type |
| E0871 | Variadic function definition |
| E0872 | Dynamic symbol type is not a foreign function or raw pointer type |
| P0008 | Unsafe precondition violated (unsafe checks) |
| PKG0011 | Linker script or link arguments declared outside the root package |

Reused: E0608 (calling conventions), E0607, E0609, E0611, E0120-E0123, E0005, E0901 (user annotations),
P0001-P0006.

## 10. Format bumps, security review points, roadmap mapping

Bumps (one per introducing phase):
- Compiler cache key `crux-cache-N` -> N+1 in H1 (debug level, sanitizer), H5 (cpu, features, package features)
  and H8 (target knobs).
- Module interface hash gains layout directives, ABI names, `Plain`/`Share`/`Transfer`, feature sets and hooks.
- `capabilities` JSON: built-in annotation list, profiles, sanitizers.
- `crux.lock` schema: enabled features (H5).
- CI ABI manifest schema: conventions, sections, visibility, weak symbols, alignment, packing, bit offsets.
- TARGETS.md: profiles and predicates.

Security review points:
- H1: symbolizer input, sanitizer runtime DLL search.
- H2: the unsafe boundary.
- H5: manifest `[features]` bounds.
- H6: root-only linker inputs.
- H8: runtime hooks and C-host symbols.
- H9: dylib search, binding-tool inputs (SDK headers).

Mapping:
- H1 = §4
- H2 = §0 (`never`, layout queries) + §3
- H3 = §0 annotations + §6
- H4 = §7
- H5 = §8.1 + §1 rule 2 (`cpu`/`features`)
- H6 = §2
- H7 = §5
- H8 = §1
- H9 = §8.2-8.5

## Calls (approved)

User approved every gap section and SH1-SH36 unchanged in a per-gap walkthrough, 19 November 2026.

- SH1 Built-in annotations in six fixed namespaces carry all directives; no new modifier keywords.
- SH2 `never` is a result-type-only marker, not a first-class bottom type.
- SH3 `static_assert` + `std::memory` layout queries; no per-field offset attribute.
- SH4 Freestanding profiles: `none-x64`, `none-arm64`, `uefi-x64`, then `none-riscv64`; hosted riscv64 deferred.
- SH5 `none-*` defaults are kernel-safe: soft float, no red zone, static relocation, small code model.
- SH6 Hooks are annotated functions in the root package; spec l.194's "or manifest" route is dropped.
- SH7 Hosted custom entry (no CRT) deferred.
- SH8 ABI name in the `extern <abi>` slot; body form = local foreign-ABI function; CI:46 amended.
- SH9 `stdcall`/`fastcall`/`thiscall` rejected on x86-64 (E0608 note); importer maps them to C.
- SH10 Weak import = optional function pointer; weak data imports deferred.
- SH11 Linker script and `link_args` are root-package only, linker scripts ELF only.
- SH12 Strict provenance with explicit expose; integer-to-pointer stays unsafe (spec l.602 literal).
- SH13 Pointer arithmetic via methods only; `add` unsafe + `inbounds`, `wrapping_add` safe; no auto-deref.
- SH14 `&raw` / `&raw mut` place-to-pointer syntax.
- SH15 Inferred `Plain` property gates safe bitcast, bytes views and `zeroed`.
- SH16 Unsafe checks (P0008) on in dev, opt-in in release.
- SH17 Debug defaults dev `full` / release `none`; budgets 1.3x edit rebuild, 1.5x cold build.
- SH18 Symbolization only out of process (`crux`); programs print raw frames + build id.
- SH19 ASan + fuzzer now, TSan with R8; no UBSan/MSan modes (unsafe checks cover Crux UB).
- SH20 Vector integer ops checked like scalars, `+%` wraps; no `==`/`<` on vectors; masks = integer lanes.
- SH21 `arch::has_feature` guard makes feature calls safe in the then-block; elsewhere `unsafe`.
- SH22 Vendor intrinsics: exact vendor names, generated from vendor data, `distinct` vendor vector types.
- SH23 Packed fields must be cleanup-free; no references to under-aligned fields.
- SH24 Bitfields via `@layout::bits(W)`; exact bits only in `c struct`; out-of-range writes trap (P0004).
- SH25 GPU layout is check-only, including `hlsl_cbuffer` for D3D12.
- SH26 C11/C++20 memory model, no `consume`; lock-free atomics only.
- SH27 C11 naming: `load()` = `seq_cst`, `load_explicit(order)`; orderings constant.
- SH28 Atomic RMW arithmetic named `fetch_add_wrapping`; no silent-wrap plain name.
- SH29 `static`, `Share`/`Transfer` and `InteriorMut` move from R8 to H4.
- SH30 Conditions: nested `any`/`all`/`not`, block-statement attachment; fields and variants deferred.
- SH31 `@build::profile` allowed; package features enforced additive.
- SH32 `Library.open` and `symbol` are unsafe; `Symbol` borrows `Library`; no current-directory search.
- SH33 COM and Objective-C as libraries + binding generators with explicit refcounts; no new syntax.
- SH34 Varargs are import-only, and arguments must be explicitly promoted.
- SH35 Placement: H1 before R1d; H2-H7 between R4 and P2; H8-H9 between R6 and G.
- SH36 Codes E0801-E0872, P0008, PKG0011.
