# H9 Native-app interop

Status: H9.0 design (lane C, 2026-11-21). Spec: `docs/Crux_Language_Spec.md` §14 "C variadic imports", "Dynamic
libraries (`std::dylib`)", "COM (Windows)", "Objective-C (macOS)" (folded from Systems Hardware amendment §8.2-8.5),
§14 "C pointer and callback contracts" + header importer ("Use Clang as the C parser ..."), §15 Codegen control rules
1-2, §19 E0870-E0872, SH32-SH34. Roadmap: `ROADMAP.md` `## H9` (+ R6 V1 row, R6a C header import tool row).
Consumers: Rhift G0 needs H9-1..H9-4 (`C:/repos/rhift-wt/g0/docs/architecture/rhift-design.md` §7 `### H9`), G1
triangle (D3D12 + DXGI + Vulkan loader), H8.7 two-ends gate (GUI app sample), G hot reload (dylib).
Order (ROADMAP G1 pull-forward, user 2026-11-21): Win / Linux part H9.1-H9.3 + H9.6 before HX2 / G1; macOS H9.4-H9.5
+ H9.7 later, off the G1 path.

## Problem

Crux reaches C only through static `extern C` imports (R6a M3). Native apps also need: `printf`-style variadic C
calls; runtime-loaded libraries (Vulkan loader, `d3d12.dll` optional paths, plugins, hot reload); Windows COM (D3D12,
DXGI, DirectComposition, WIC are COM-only); macOS Objective-C messaging + Blocks (AppKit, Metal, GCD). Each is an ABI
surface where a silent mismatch is a crash or memory corruption, and two (dylib search, binding inputs) are
security surfaces. Spec §14 fixes the shape (no new syntax, library + binding generator, explicit refcounts); this
doc fixes ABI rules per target, std API details, binding-tool modes, tests and steps.

## Approach

### Dependencies (no duplicate)
- `extern C` calls / exports, `c struct` by value, callbacks: R6a M3 (`ROADMAP.md` R6 rows). H9 tests start after M3.
- Record layout of vtables, descriptors, D3D12 / Vulkan structs, `distinct` handles: H3 (`layout-control.md` H3.1b
  engine, H3.1c `distinct`, D-C63 conversions). H9 emits `c struct` + `distinct`; never computes layout itself.
- Provenance of pointers from `dlsym` / `GetProcAddress`, COM out-params, `objc_msgSend` results: foreign allocation
  (`raw-memory.md` D572); no expose / from_exposed in bindings. FFI twin shapes per D576-D578 (M3 rows).
- Binding tool = R6a "C header import tool" (libclang adapter, manifest, cache keys per spec §14). H9 adds modes
  (COM, ObjC) + overlay inputs (SAL, vk.xml); the tool's core design lives with that R6a row.
- Atomics (`Atomic<u32>` refcounts, selector caches): H4. Steps needing them say so (H9.3d, H9.4, H9.5).

### C variadic imports (spec §14; H9.1)
- `extern C fn printf(format: const c_char*, ...): c_int;` -> LLVM function type `i32 (ptr, ...)`; each call site
  emits `call i32 (ptr, ...) @printf(...)` with the fixed-param count of the declaration, so LLVM applies the target's
  variadic convention (al count, GPR/XMM duplication, Apple stack slots). No Crux-side classification.
- Promotion check (E0870, D-C66 [L]): allowed variadic argument types = `c_int` / `c_uint` and every wider integer
  (`c_long`, `c_ulong`, `c_longlong`, `i32`, `u32`, `i64`, `u64`, `isize`, `usize`), `f64`, raw pointers / nullable
  raw pointers, `extern <abi> fn` pointers. Refused with the `as` fix: `f32` (-> `as f64`), `bool`, `i8` / `u8` /
  `i16` / `u16` / `c_char` / `c_short` (-> `as c_int`), aggregates, `c enum` (-> `.repr() as c_int`), `distinct`
  (-> `.repr()`), slices / `StringView` / references (no auto pointer, spec §14 contracts), untyped `null` (-> typed
  `null as void*?`), integer literals only when they fit `c_int` (literal types to `c_int`; larger -> `as c_longlong` fix; never suggest `c_long`, 32 bit on windows-x64 / windows-arm64).
- `...` on a definition or `export C` -> E0871 (`va_list` / `vprintf` deferred, spec). `extern C fn(c_int, ...)`
  pointer types are allowed, call-only (D-C78): a variadic from `Symbol.get` / a proc-addr table is called with the
  same promotion rules; no Crux fn can coerce to one (Crux has no variadic definitions).
- Lowering attrs on variadic args match clang: `noundef` on every arg; no `signext` / `zeroext` (promoted types need
  none); pointer args plain `ptr`.

Variadic ABI per profile (LLVM does it given the vararg type; tests prove Crux emits what clang emits):

| Profile | Fixed args | Variadic args | Crux / clang IR to match |
|---|---|---|---|
| `windows-x64` | rcx rdx r8 r9 / xmm0-3, 32-byte home | `f64` in GPR **and** XMM for slots 1-4 (callee spills to home) | `call (ptr, ...)` + `double` arg; no `inreg` |
| `windows-arm64` | variadic callee: **all** args (fixed too, floats too) in x0-x7, then stack | as fixed: x0-x7 then stack, floats in GPRs | same IR; triple `aarch64-pc-windows-msvc` |
| `linux-x64` | sysv classes | as fixed; caller sets `al` = upper bound of XMM used | same IR (backend sets `al`) |
| `linux-arm64` | AAPCS64 | as fixed (x0-x7 / v0-v7), `va_list` struct is callee side | same IR |
| `macos-x64` | sysv | as linux-x64 | same IR |
| `macos-arm64` | AAPCS64 Apple | **every variadic on the stack**, 8-byte slots, after fixed regs | same IR; fixed-param count must be exact |

### `std::dylib` (spec §14; H9.2; Rhift H9-3)
- API (spec): `unsafe fn Library.open(path: PathView): Library fails DylibError`, `unsafe fn
  Library.symbol<F>(self: &Library, name: StringView): Symbol<F> fails DylibError from self`, `Symbol<F>.get(): F`
  (copy-out = caller obligation, spec), drop = `dlclose` / `FreeLibrary`. `F` checked at the call: `extern <abi> fn`
  type or raw pointer, else E0872.
- Search (D-C68 [L], security): a path containing a separator must be absolute, else `DylibError.RelativePath`
  (closes `./x.so` = current directory). Bare name: Windows `LoadLibraryExW(name, null,
  LOAD_LIBRARY_SEARCH_SYSTEM32)`; absolute path: `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32`
  (dependencies never from cwd / PATH). Linux bare: `dlopen(name, RTLD_NOW | RTLD_LOCAL)` (ld.so policy: rpath,
  `LD_LIBRARY_PATH`, cache, system dirs) but refused with `DylibError.UnsafeSearchPath` when `LD_LIBRARY_PATH` has an
  empty or relative element (glibc reads those as cwd). macOS bare: std tries `/usr/lib/<name>`, then `/System/
  Library/Frameworks/<N>.framework/<N>`, `dlopen` on each absolute candidate directly, no existence check (macOS
  11+ system libs live only in the dyld shared cache, `stat` fails); never the exe dir (spec §14: exact path or
  system dirs; bundled libs use `open_beside_exe`, same as Win / Linux). Name is
  converted to NUL-terminated UTF-16 / UTF-8 once; interior NUL -> `DylibError.InvalidName`.
- `unsafe fn Library.open_beside_exe(name)` (unsafe like `open`: initializers run): path = exe dir + name,
  for plugins / bundled `vulkan-1.dll` / hot reload.
- Symbol names: NUL-terminated copy (interior NUL -> `InvalidName`); `dlerror` / `GetLastError` text captured into
  `DylibError.Missing { name, os_message }`; `dlerror` is thread-local, read right after the failing call.
- **H9-3 answer: `Library.load_table<T>()` (D-C69 [L])** — `unsafe fn Library.load_table<T>(self: own Library):
  Loaded<T> fails DylibError`. `T` = `c struct` whose every field is an `extern <abi> fn` type or raw pointer
  (E0872 names the bad field); optional field `(extern C fn ...)?` -> null when absent, required field absent ->
  `DylibError.Missing`. Symbol name = field name, or `@link::name("vkCreateInstance")` on the field (registry row
  in `link` namespace, layout-control.md annotation framework). `Loaded<T>` owns library + table; `loaded.fns():
  &T` borrows the owner, so the table never outlives the library without an unsafe copy-out (same obligation as
  `Symbol.get`). Drop closes the library after the table.
- Proc-addr loaders (Vulkan `vkGetInstanceProcAddr` / `vkGetDeviceProcAddr`, GL `wglGetProcAddress`): `unsafe fn
  dylib::resolve_table<T>(lookup: &mut FnMut(name: const c_char*): void*?): T fails DylibError` fills the same
  table shape from any resolver; validity tied to the owning instance / device is the caller's (Rhift) obligation,
  documented at the call (spec: loading does not prove lifetime).

### COM (Windows; spec §14; H9.3; Rhift H9-1, H9-4)
- Interfaces: binding-tool COM mode reads the SDK **C declarations** (`CINTERFACE` / `COBJMACROS` defined, so
  `d3d12.h` / `dxgi1_6.h` / `dcomp.h` / `wincodec.h` expose `ID3D12DeviceVtbl` structs). Emits per interface:
  `c struct IFooVtbl { ...: extern C fn(this: IFoo*, ...): ... }` (inherited slots flattened in order), `c struct
  IFoo { vtbl: const IFooVtbl* }`, `const IID_IFoo: Guid`, typed wrapper methods on `Com<IFoo>`, `interface` cast
  table (base chain for `cast<U>` without QueryInterface when statically known up-cast).
- Struct returns (H9-1, D-C71): COM methods are C++ member functions; MSVC returns every aggregate through a hidden
  pointer **after** `this` (`this, RetVal*, args...`) and returns `RetVal*` in rax, even 8-byte structs. Older SDK C
  declarations spell the by-value form (C3's bug: `GetCPUDescriptorHandleForHeapStart` corrupted). Rule: for any
  COM-mode method whose C declaration returns an aggregate by value, the tool emits the member-function form
  `extern C fn(this: IFoo*, ret: R*): R*` (newer SDKs already declare this); the wrapper hides it and returns `R`.
  No new ABI name (`thiscall` stays 32-bit only, Codegen rule 1).
- `Com<T>` (spec): owns one reference, `clone` = AddRef, drop = Release, `cast<U>(): Com<U> fails HResult` =
  QueryInterface; `Com<T>.from_raw(p: T*): Com<T>` unsafe (adopts a reference), `into_raw`. Out-params
  `_COM_Outptr_ void** ppv` + `REFIID` pairs -> `create<U>(...)`: `Com<U> fails HResult` with IID from `U`.
- HRESULT (D-C72 [L]): `distinct HResult: i32` (H3.1c). Wrapper `fails HResult` when `hr < 0`; success codes > 0
  (`S_FALSE`, `DXGI_STATUS_OCCLUDED`) returned as the value only for methods the binding config marks `status`
  (`IDXGISwapChain.Present` -> `HResult fails HResult`); unmarked methods drop them. `HResult.message()` via
  `FormatMessageW` (std::win).
- Thread-safety (H9-4, D-C75): binding config lists `share` / `transfer` per interface with an SDK doc citation;
  the tool emits `unsafe impl Share for Com<ID3D12Device>` with the citation as the invariant comment (E0863 met);
  unlisted interfaces are neither (D3D12 command lists: `transfer` only).
- Safe calls (H9.3e, user overrule of D-C338; D-C352..D-C362): `com.get().Method(..)` needs no `unsafe` when the
  binding proves every argument. Two holes closed first:
  - Forging: a wrapper trusts `self` to be the interface of a live object. bind-c emits each interface as a
    sealed plain struct, not a `c struct`: `pub struct IFoo impl unsafe com::Interface { lpVtbl: const
    IFooVtbl*; com_seal: com::Sealed; }`. Private fields -> no literal, read or write outside the generated module
    (E0111); `com::Sealed` is a zero-sized type with a destructor -> `IFoo` is not Copy, so `*com.get()` (a copy
    whose address is not the object) is E0205. No safe code makes or gets an `IFoo` value or `&mut IFoo`: a `&IFoo`
    comes only from `Com<T>.get()` (or an `unsafe` deref). Layout: one sized field, so the reference spans the
    object's vtable pointer; no `IFoo` value is ever created. Interfaces without an IID are sealed the same way.
  - Fake interfaces: `com::Interface` is an `unsafe interface` (spec section 11, D840): `iid()` + layout are the
    implementer's promise, else `cast<Fake>()` + `get()` reads a user struct over a COM object. bind-c writes
    `impl unsafe com::Interface` with a `///` invariant; std's `IUnknown` is sealed the same way.
- Safe wrapper rule: `pub fn` (else `pub unsafe fn`) when every wrapper parameter is safe-typed:
  - pointer-free values (scalars, enums, records / arrays of them; unions and anything holding a raw or fn
    pointer are not), `&bstr::Bstr`, the `Com<Y>` / `<U: com::Interface>` / `Bstr` / member-return result forms;
  - SAL-proved pointers to a pointer-free `T` (bind-c reads `_In_` / `_In_opt_` / `_Out_` / `_Inout_` and their
    MIDL spellings `__RPC__in` / `__RPC__in_opt` / `__RPC__out` / `__RPC__inout(_opt)`, D-C357):
    `_In_ const T*` -> `&T`, `_In_opt_ const T*` -> `(&T)?` (`com::opt_ptr`), `_Out_` / `_Inout_ T*` -> `&mut T`;
    a bound interface `_In_ X*` -> `&X` (`com::this_ptr`), `_In_opt_ X*` -> `(&X)?` (`com::opt_this`).
  - an interface borrow (`&X` / `(&X)?`, not `self`, not an out slot) proves the wrapper only under an
    overlay `[[addref]]` entry for that method (`interface`, `method`, `reason`) or `method = "*"` (every
    method of the interface): retention is not in the header, so default-deny (D-C363). Unvouched -> same
    parameter types, `pub unsafe fn`. Entries no borrowed interface argument asked for are reported.
  - never a COM aggregation outer (D-C362): an interface parameter whose name contains (any case) `outer`,
    `ctrlunk`, `unkcontrol` or `controlling` (`pUnkOuter`, `pCtrlUnk`, `pUnkControlling`,
    `controllingUnknown`) keeps the raw pointer: the inner object holds it without AddRef.
  - never a character / 1- or 2-byte integer pointee in any direction (`_In_ LPCWSTR`, `LPCSTR`, `_Out_` /
    `_Inout_` / `__RPC__inout LPWSTR`, `char*`): a string buffer, so the callee reads or writes past a
    one-element borrow (D-C354, D-C361).
  - never a parameter carrying any sized annotation (SAL `_In_reads_` / `_Out_writes_` / `_Inout_updates_` /
    `_Out_cap_` .., MIDL `__RPC__*_ecount*` / `_bcount*`, SAL 1 `__in_ecount`): an array (D-C358).
  - never a pointer when the method has a count-like integer parameter (D-C359; SAL understates arrays:
    d3d12.h `OMSetRenderTargets(NumRenderTargetDescriptors, _In_opt_ const HANDLE* p..)`), unless overlay
    `[[single]]` (`interface`, `method`, `param`) states one element. Count-like = integer whose name has
    `num` / `count` / `elements`, ends `size` / `length` / `len`, is `n` / `c`, or Hungarian `c` / `cb` / `cch` /
    `n` + upper-case letter / digit / `_` (`cCount`, `nItems`, `cbData`). Interface `&X` / `(&X)?` are
    exempt (one object). Limits: a count named otherwise (`Width`, `Rects`), or a count in a record field, or
    an array sized by a constant, is not seen: SAL is trusted there; misses go to overlay `[[unsafe]]`.
  - never an address-like value, by value, by pointer or inside a record (D-C360): a typedef / record name on
    the type's sugar chain containing `HANDLE` / `ADDRESS` (any case), a record whose sole field is a
    pointer-sized integer `ptr` / `address` / `addr`, or a name listed under overlay `[[address]]` (`type`;
    an entry no wrapper reaches is reported). d3d12.h `D3D12_CPU_DESCRIPTOR_HANDLE { SIZE_T ptr; }` passed to
    `CreateSampler` = arbitrary CPU write. Limits: a plain `UINT64` / `SIZE_T` address field with neither
    name is not seen (overlay or `[[unsafe]]`).
  - trailing result forms (`Com<U>` for `REFIID, void**`, `Com<Y>` for `Y**`, `Bstr` for `BSTR*`) only under
    an explicit single-element out annotation on that slot (`_COM_Outptr_[opt_]`, `_Outptr_*`, `_Out_[opt_]`,
    `__RPC__deref_out[_opt]`, D-C358); a sized slot falls back to the raw parameter, an unannotated one keeps
    the result form but `unsafe`.
  - anything else (`void*`, unannotated pointers, records holding pointers, `X**` arrays) keeps the raw
    parameter and the whole wrapper stays `unsafe`. Overlay `[[unsafe]]` (`interface`, `method`) keeps a proved
    method `unsafe` when its contract is more than argument validity (a pointer the callee keeps past the call,
    GPU-side state).
- Still `unsafe`: `Com.from_raw` / `adopt_out` / `adopt_ptr`, `this_ptr` / `void_slot` / `out_slot`, direct vtable
  slot calls, raw `extern C` functions (`CreateDXGIFactory2`, `D3D12CreateDevice`), `impl unsafe com::Interface`.
- Crux-implemented interfaces (D-C73 [L]; as built: D-C398, `com::Object<V, T>` with the vtable inline): `com::Object<T: IStreamImpl>` = `c struct { vtbl: const IStreamVtbl*,
  refs: Atomic<u32>, value: T }`; one static vtable per `T` of `extern C fn` thunks defined inside the generic
  (Codegen rule 2 "local C-ABI-only functions", per-instance, mangled, never exported; spec rule 2 gains this
  sentence when H9.3d lands). QueryInterface answers the interface chain + IUnknown; panics never cross the vtable
  (panic in a thunk = abort, spec :504 "Panics abort"; no catch exists, same as ObjC methods). Needs H4 atomics (free-threaded callers).

COM ABI per profile (vs clang `-target <triple>` C twin of the CINTERFACE vtbl + MSVC member form):

| Profile | `this` | Aggregate return | HRESULT | Check |
|---|---|---|---|---|
| `windows-x64` | rcx | hidden `RetVal*` in rdx (after `this`), returned in rax, all sizes | i32 in eax | run (WIC, D3D12 WARP) |
| `windows-arm64` | x0 | member functions: hidden pointer in x1 (not x8), returned in x0 | w0 | IR vs clang only |

### Binding overlays (Rhift H9-2; H9.3a; D-C74 [L])
- Overlay inputs to the header import tool (spec §14 inputs list gains "annotation overlays"): (1) SAL from
  Windows SDK headers, (2) Vulkan registry `vk.xml` `len` / `optional` / `noautovalidity`, (3) hand overlay TOML per
  package (same keys; overrides win, conflict with a source annotation -> E0803 "source vs binding configuration").
- SAL extraction: libclang `CXTranslationUnit_DetailedPreprocessingRecord`; each `MacroExpansion` cursor whose
  range sits in a parameter / return decl and whose name is in the SAL table (`_In_`, `_In_opt_`, `_Out_`,
  `_Inout_`, `_In_reads_(n)`, `_In_reads_bytes_(n)`, `_Out_writes_(n)`, `_Out_writes_to_(n, c)`, `_COM_Outptr_`,
  `_COM_Outptr_opt_`, `_Outptr_opt_result_maybenull_`, `_Ret_maybenull_`) maps to a contract; argument text
  resolved to a sibling parameter name or a constant, else contract `unknown` + report line (never guessed).
- Contract -> output: `_In_` / `_Out_` -> manifest `nonnull` obligation, raw type stays `T*` (non-optional) only in
  the typed wrapper; `_In_opt_` -> `T*?`; `_In_reads_(n)` / vk `len="n"` -> wrapper takes `Slice<T>` and passes
  `.len()` as `n` (narrowing checked at run time: length over the C type -> `fails`); `_Out_writes_(n)` -> `&mut Slice<Uninit<T>>`
  (raw-memory.md rule 8); `_COM_Outptr_` -> `Com<T>` result. Raw `extern C` decls always keep the C spelling
  (`T*?`), wrappers carry the proved contract (spec: annotations are obligations, not lifetime proofs).
- vk.xml: parsed by `scripts/` side of the tool (std XML not required: pinned Python `xml.etree` at generation
  time, bounded: file <= 64 MiB, depth <= 64, entity expansion off); `len` expressions limited to a param name,
  `null-terminated`, or `a->b` member paths (others -> `unknown`).
- (user-approved 2026-11-23, D-C238) Three more contract kinds, same never-guess rule (no stated source ->
  raw decl only + report line):
  1. Ownership pairs: create + destroy stated by a source (vk.xml handle `parent` + `vkDestroy*` / `vkFree*`;
     WinMD `RAIIFree`; overlay `owner = { destroy = "CloseHandle" }`) -> wrapper returns a linear owner type,
     drop calls destroy (with parent arg when vk.xml names one); leak / double free = compile error.
  2. Error conventions: vk.xml `successcodes` / `errorcodes` -> `fails VkError` (non-error success codes stay
     in the ok value); WinMD `SetLastError` / BOOL-return / `HANDLE` invalid sentinel -> `fails Win32Error`
     from `GetLastError` read right after the call; overlay key `errors = ...` for other libraries.
  3. Windows metadata (WinMD, `Windows.Win32.winmd` from the win32metadata project, MIT) as an input beside
     SAL: `NativeArrayInfo` (length param), `RAIIFree`, `[Optional]` / `[Out]` / `[RetVal]`, typed flag
     enums tied to `DWORD` params (`AssociatedEnum`). Read via ECMA-335 metadata tables (bounded parser:
     untrusted file, size / table / heap limits, fuzzed). WinMD wins over SAL on conflict -> report line.
  Checks: vk `VkBuffer` owner drop calls `vkDestroyBuffer(device, ..)` once (trace); `CreateFileW` failure
  -> `Win32Error` with code; flags param typed; WinMD parser fuzz corpus; unannotated fn stays raw only.

### Objective-C (macOS; spec §14; H9.4)
- `objc::Class.get(name)` = `objc_getClass`; selectors: per-selector `static SEL_X: Atomic<usize>` (relaxed load,
  `sel_registerName` on 0, idempotent so the race is benign; D-C76), no load-time registration.
- Sends: binding-tool ObjC mode (libclang ObjC: `@interface`, methods, properties, nullability `_Nonnull` /
  `_Nullable`) emits one `extern C fn` cast of `objc_msgSend` per selector signature. Variant table below; the
  tool picks the variant from clang's classification of the return type, never from size guesses.
- `Id<T>`: explicit `retain` / `release` (no ARC); `objc::autorelease_pool(body)` = push / pop around `body`.
- Class definitions: `objc_allocateClassPair` + `class_addMethod(cls, sel, imp, types)` with generated type
  encodings (`@encode` rules from clang `ObjCEncodeExpr` on the twin) + one ivar holding the Crux state pointer;
  methods = `extern C fn(self: Id, cmd: Sel, ...)` thunks; panic -> abort (no ObjC exceptions cross).

| Profile | Plain / pointer return | Struct in memory (sysv MEMORY / > 16 B) | `long double` | Check |
|---|---|---|---|---|
| `macos-x64` | `objc_msgSend` | `objc_msgSend_stret(ret*, self, sel, ...)` | `objc_msgSend_fpret` (x87) | run (macOS host) |
| `macos-arm64` | `objc_msgSend` | `objc_msgSend` (indirect result in x8, no stret) | n/a (= double) | run (macOS host) |

`macos-x64` `_Complex long double` return -> `objc_msgSend_fp2ret` (x87 pair); arm64 has no variant.

### Blocks (macOS; H9.5; D-C77 [L])
- Layout (Apple Block ABI; `c struct`, H3): `{ isa: void*, flags: i32, reserved: i32, invoke: extern C fn(block:
  void*, ...), descriptor: const Desc* }`, `Desc { reserved: usize, size: usize, copy?, dispose?, signature: const
  c_char* }`. Flags: `BLOCK_HAS_COPY_DISPOSE` 1<<25, `BLOCK_IS_GLOBAL` 1<<28, `BLOCK_HAS_SIGNATURE` 1<<30.
- Global block from a non-capturing fn: static, `isa = &_NSConcreteGlobalBlock`, flags GLOBAL | SIGNATURE.
- Stack block for synchronous calls (`dispatch_sync`, `enumerateObjectsUsingBlock:`): `objc::with_block(f: &Fn(..),
  body)` builds a stack block pointing at the borrowed closure, no allocation, no copy helper; the borrow keeps it
  valid; if the callee `Block_copy`s it (escapes), copy helper is absent -> the binding config marks the parameter
  `noescape` (from clang `__attribute__((noescape))`, which `NS_NOESCAPE` / `DISPATCH_NOESCAPE` expand to), and
  only `noescape` params accept `with_block`.
- Heap-capable block from `own Fn` (`dispatch_async`): stack block whose capture = pointer to a refcounted box
  (`Atomic<u32>` + `own Fn`); copy helper increments, dispose decrements + drops at 0; the creating scope holds the initial ref and releases
  it at scope exit (callee `Block_copy` keeps the box alive past it). Requires `F: Transfer`
  (queues run it elsewhere).

## Rhift H9 needs (G0 §7) — each met or answered

| Need | Answer |
|---|---|
| H9-1 COM mode from `d3d12.h` / `dxgi1_6.h` / `dcomp.h` C decls incl. struct-returning methods | met: H9.3b COM mode + D-C71 member-form rule; one test per shape: 8-byte (`GetCPUDescriptorHandleForHeapStart`), 8-byte LUID (`GetAdapterLuid`), large (`ID3D12Resource.GetDesc` 56 B), plus an old-SDK by-value declaration rewritten (N10-N12) |
| H9-2 SAL -> pointer contracts; vk.xml `len` / `optional` | met for G1 (H9.6 final): H9.3a overlays (D-C74), language rule = spec §14 importer inputs gain annotation overlays; contracts reach the manifest, every bound tested one-over (H9.6). Open: typed `Slice` / `Com` wrappers (H9.3a slice 2) + D-C238 ownership / error conventions (slice 3); G1 calls those raw meanwhile |
| H9-3 library + symbols bundle | met: D-C69 `Library.load_table<T>()` -> `Loaded<T>` owning both (safe `&T` access) + `resolve_table<T>` for proc-addr loaders (H9.2b). Language first: no Rhift-side raw-pointer bundle needed |
| H9-4 per-interface Share / Transfer | met: D-C75 binding config -> `unsafe impl` with SDK citation (H9.3c) |

## Adversarial catalogue (clang / rustc / windows-rs / objc2 issues -> Crux)
Each row: case — expected — test (step).

- N1 `printf("%f", x)` with `x: f32` — E0870 fix `as f64` (H9.1a)
- N2 `printf("%d", b)` with `b: u8` / `bool` / `c_char` — E0870 fix `as c_int` (H9.1a)
- N3 `printf("%s", s)` with `s: StringView` — E0870 (no auto pointer), fix `.c_str()` / raw pointer (H9.1a)
- N4 `printf("%p", null)` — E0870 fix typed `null as void*?` (H9.1a)
- N5 `printf("%lld", 1 << 40)` literal over c_int — E0870 fix `as c_longlong` (H9.1a)
- N6 `fn f(a: c_int, ...) {}` / `export C fn ...` — E0871; `extern C fn(c_int, ...)` pointer from `Symbol.get` —
  call accepted with promotion rules (D-C78) (H9.1a)
- N7 win64 `printf("%f %f %f %f %f", ...)` (5 doubles: GPR+XMM dup, 5th on stack) — output == C twin (H9.1b)
- N8 sysv `printf` with 9 doubles (> 8 XMM) — `al` = 8, output == C twin (H9.1b)
- N9 Apple arm64 fixed-param count off by one — IR vs clang mismatch caught on `macos-arm64` IR row (H9.1b)
- N10 `GetCPUDescriptorHandleForHeapStart` by-value spelling in header — tool emits member form; run returns heap
  start (D3D12 WARP) (H9.3b)
- N11 `GetAdapterLuid` (8-byte LUID) — member form, matches `DXGI_ADAPTER_DESC.AdapterLuid` (H9.3b)
- N12 `ID3D12Resource.GetDesc` (56 B) — hidden pointer after `this`, rax == ret (H9.3b)
- N13 `Library.open("./evil.dll")` / `"evil/x.so"` — `DylibError.RelativePath` (H9.2a)
- N14 bare `Library.open("x.dll")` with `x.dll` planted in cwd + PATH — not loaded (System32 only) (H9.2a)
- N15 Linux `LD_LIBRARY_PATH=":/opt"` + bare name — `DylibError.UnsafeSearchPath` (H9.2a)
- N16 `Symbol` used after its `Library` dropped — borrow error (E02xx loan) (H9.2a)
- N17 `lib.symbol<u32>("x")` / `symbol<String>` — E0872 (H9.2a)
- N18 name with interior NUL — `DylibError.InvalidName`, no truncated lookup (H9.2a)
- N19 `load_table<T>` with a `u32` field — E0872 names field; required symbol missing — `Missing { name }`;
  optional missing — null (H9.2b)
- N20 `Loaded<T>.fns()` reference held past `Loaded` drop — borrow error (H9.2b)
- N21 `Com<T>` clone / drop pairs — AddRef / Release counts == C twin counter object (H9.3c)
- N22 `cast<U>` on unsupported IID — `fails HResult(E_NOINTERFACE)`, no leaked reference (H9.3c)
- N23 `Present` returning `DXGI_STATUS_OCCLUDED` (> 0) — value, not failure, when marked `status` (H9.3c)
- N24 `Com<ID3D12GraphicsCommandList>` sent to a thread — ok (transfer); shared `&` across threads — E0863 (H9.3c)
- N25 Crux `IStream` QueryInterface for IUnknown / IStream / ISequentialStream — S_OK same pointer; other —
  E_NOINTERFACE + null out (H9.3d)
- N26 panic inside a Crux COM method — process aborts, no unwind into WIC (subprocess abort test) (H9.3d)
- N27 SAL `_In_reads_(n)` where `n` names no parameter — contract `unknown` + report line, raw decl only (H9.3a)
- N28 vk.xml `len="latexmath:[...]"` — `unknown`, raw decl only; billion-laughs entity file — refused (H9.3a)
- N29 overlay says non-null, header says `_In_opt_` — E0803 (H9.3a)
- N30 ObjC method returning `NSRect` (32 B) on x86-64 — `_stret`; on arm64 plain `objc_msgSend` (H9.4)
- N31 selector cache raced by 8 threads — one SEL value, no crash (H9.4)
- N32 `with_block` passed to a non-`noescape` param — compile error (binding E-code from H9.5) (H9.5)
- N33 `dispatch_async` heap block copied twice + released — dispose once, closure dropped once (H9.5)

## Steps (each < 1 h; ROADMAP ids kept, sub-letters = slices; Win / Linux first)
- H9.1a varargs check: parse `...` on `extern` imports (if R6 V1 has not, D-C65), E0870 promotion table (D-C66),
  E0871 sites, lowering `call (T, ...)`. Tests: N1-N6, IR grep on 6 profiles. Ticks R6 V1 row too.
- H9.1b varargs ABI twins: `printf` / `snprintf` run twins Win (UCRT) + Linux (glibc) O0 + O2 (N7, N8); clang
  `-S -emit-llvm` call-shape oracle on 6 profiles (N9, D-C67).
- H9.2a `std::dylib` core: `Library.open` / `open_beside_exe` / `symbol` / `Symbol.get`, search rules (D-C68),
  `DylibError`, E0872. Tests: load / call / close a test DLL / .so built by ctest; N13-N18.
- H9.2b `load_table<T>` + `Loaded<T>` + `@link::name` field row + `resolve_table<T>` (D-C69). Tests: N19, N20,
  Vulkan-loader-shaped table against a fake `vkGetInstanceProcAddr` library.
- H9.3a binding overlays (D-C74): SAL extraction + vk.xml + overlay TOML in the header tool; manifest contracts;
  wrapper `Slice` / `Com` outputs. Tests: N27-N29, fixture header with SAL macros, trimmed vk.xml fixture.
- H9.3b COM mode: vtbl / IID / wrapper generation from CINTERFACE decls, member-form struct returns (D-C71). Tests:
  generated module for a fixture header + `d3d12.h` subset; N10-N12 (WARP device, Win only).
- H9.3c `Com<T>` + `HResult` (D-C72) + Share / Transfer config (D-C75). Tests: N21-N24; WIC decodes a PNG via
  `CoCreateInstance` (ROADMAP H9.3 check part 1).
- H9.3d Crux-implemented interfaces (D-C73; after H4 atomics). Tests: N25, N26; WIC consumes a Crux `IStream`
  (check part 2).
- H9.6 Win / Linux phase end: security review (dylib search, overlay / header inputs), reviewer high, gates G1 G8
  G2 G7 G3 + G4 Linux. Gate for HX2 / G1.
- H9.4a ObjC runtime: `Class`, selectors (D-C76), `Id<T>`, autorelease pool, msgSend variants. Test IR vs clang on
  both macOS profiles (Windows host); run tests stay open until a macOS host runs them (spec M7).
- H9.4b ObjC binding-tool mode + class definitions. Check (macOS): NSString round trip, Crux subclass method
  called by Foundation (N30, N31).
- H9.5a Blocks global + stack (`with_block`, `noescape`). H9.5b heap blocks from `own Fn` (D-C77). Check (macOS):
  `dispatch_sync` + NSArray enumerate with captured state (N32, N33).
- H9.7 macOS phase end: reviewer high (ObjC / Block ABI) on a macOS host run; rows stay open until then.

## File map
- `src/parser.cpp` — `...` in `extern` param lists (if V1 absent); `src/checker.cpp` — E0870 / E0871 / E0872
- `src/lowering/abi.cpp`, `expressions.cpp` — vararg function types + call sites
- `std/dylib.cx` (+ `std/sys/{win,posix}/dylib.cx`) — Library, Symbol, Loaded, resolve_table, DylibError
- `std/win/com.cx` — `Com<T>`, `HResult`, `Guid`, `com::Object<T>`; `std/objc/*.cx` — Class, Sel, Id, Block
- binding tool (R6a header tool home) — COM mode, ObjC mode, overlays (SAL, vk.xml, TOML), manifest contracts
- `src/annotations.cpp` — `@link::name` on `c struct` fields (registry row)
- `tests/test_compiler.py` (E0870-E0872, IR rows), `tests/interop_twins/` (new: variadic C twins, test DLL / .so,
  COM counter object, WIC PNG fixture), `tests/fixtures/bindings/` (SAL header, trimmed vk.xml, d3d12 subset)
- `docs/manual/` chapter "Native interop" + ch. 13 rows E0870-E0872 (lane C, after H9.3)

## Verification plan
- Per step: tests named in Steps (FAST MODE examples, but ABI rows keep full twins: ABI = correctness).
- Varargs oracle (D-C67): for each test call, a C twin compiled with `clang -S -emit-llvm --target=<triple>` for the
  6 profiles; compare normalized call instruction (callee type, arg types, attrs). Run twins Win + Linux (WSL), O0
  + O2, stdout byte-compared.
- Dylib: ctest builds a tiny C library per host; planted-file tests (N14) in a scratch dir set as cwd; Linux env
  tests set `LD_LIBRARY_PATH` per subprocess.
- COM: generated module for fixture headers diffed against a committed golden (re-record only with reason); WARP
  D3D12 device + WIC run tests on the Windows host only; refcounts via a C counter object.
- ObjC / Blocks: IR vs clang on macOS profiles from Windows host; execution only on a macOS host (never claimed
  before, spec §14 + M7).
- Security (H9.6): search-path tests, overlay parser bounds (N28), interior-NUL names.

## Calls (lane C D-C65-D-C77; user review = language-shaping marked [L])
- D-C65 R6 V1 "calls to C variadics" and H9.1 are one feature: whichever lands first implements; H9.1a ticks V1 if
  V1 is still open, H9.1b adds the per-target matrix V1 lacks (Win + Linux run only there).
- D-C66 [L] Promotion table above: integer literals type to `c_int` at a variadic slot; `distinct` / `c enum` need
  `.repr()` (explicit per T5, even when the repr is promoted); untyped `null` refused.
- D-C67 Varargs oracle = clang IR call shape on 6 profiles + Win / Linux run twins (same pattern as D-C54).
- D-C68 [L] Dylib search: separator paths must be absolute; Windows bare = System32 only, absolute = DLL dir +
  System32 for deps; Linux bare = ld.so policy minus empty / relative `LD_LIBRARY_PATH` elements; macOS bare = fixed
  system list (`dlopen` each candidate, no stat; no exe dir). `open_beside_exe` for bundled libs. Alternative: refuse bare names entirely.
- D-C69 [L] H9-3: `load_table<T>` consumes the `Library` into `Loaded<T>` (one owner, safe `&T`); symbol name =
  field name or `@link::name`; optional fields via `?`; `resolve_table<T>` for proc-addr loaders (caller-tied
  validity). Alternative rejected: `Symbol` arrays borrowing a library (self-referential struct, no language
  support).
- D-C70 `Library` drop always closes (no refcount / leak flag); hot reload (G) reopens. `Library.leak()` deferred
  until a need.
- D-C71 COM aggregate returns always use the MSVC member form (`this, ret*` -> `ret*`) whatever the header spells;
  no new ABI name.
- D-C72 [L] `HResult` = `distinct i32`; `fails` on `< 0`; positive success codes only for config-marked `status`
  methods.
- D-C73 [L] `extern C fn` definitions inside generic items allowed (per instance, mangled, never exported) for
  generic COM vtables; spec §15 Codegen rule 2 gets the sentence in H9.3d. Crux COM refcounts = `Atomic<u32>` (H4).
- D-C74 [L] Annotation overlays (SAL, vk.xml, TOML) are header-tool inputs; raw decls keep C nullability, only
  wrappers carry proved contracts; conflicts -> E0803; unknown contracts reported, never guessed.
- D-C75 Share / Transfer per COM interface from binding config with SDK citation -> `unsafe impl` (E0863 comment).
- D-C238 (user 2026-11-23) Binding overlays add ownership pairs, error conventions, WinMD input; never guessed.
- D-C76 ObjC selectors cached lazily in relaxed atomic statics (benign idempotent race).
- D-C77 [L] Blocks: `with_block` (stack, borrowed `&Fn`, `noescape` params only) + heap blocks from `own Fn` via a
  refcounted box, `F: Transfer`; global blocks from non-capturing fns.
- D-C78 [L] (s1-fmt-4, H9.0 review) `...` in `extern C fn` pointer types allowed, call-only (dlsym'd variadics);
  E0871 stays for definitions / `export C`. Alternative: refuse (forces a C shim per variadic symbol).
- D-C73 note (s1-fmt-4, H9.0 review): Crux COM thunk panic = abort (spec "Panics abort"), not `E_UNEXPECTED`.

- D-C332 [L] (H9.2a) `DylibError` = struct `{ kind: DylibErrorKind, name: String, os_message: String }` with a
  snake_case kind enum (`relative_path`, `unsafe_search_path`, `invalid_name`, `missing`, `out_of_memory`), not
  payload variants: one shape to match and print; `os_message` capped at 1 KiB (`dlerror`) / 512 UTF-16 units
  (`FormatMessageW`). `Missing { name }` of D-C69 = kind `missing` + `name`.
- D-C333 (H9.2a) E0872 sealed by path (`std.dylib` `Library.symbol` / `load_table` / `resolve_table`, like
  `Arena.create`), no user-visible bound kind; checked per call with a concrete type argument. Alternative: a
  `ForeignSymbol` marker bound (needs bound syntax for "fn pointer or raw pointer").
- D-C334 (H9.2a) Windows: `\` and `:` count as separators, so `C:x.dll` (drive-relative) is `relative_path`;
  `open_beside_exe` also refuses `.` / `..` and any separator (`invalid_name`).
- D-C335 [L] (H9.2b) **Overruled (user 2026-11-25) -> pull `reflect` forward (ROADMAP Rhift need L-7).** No general reflection: the table shape comes from a `@runtime::builtin` in std::dylib,
  `link_table<T>(): StringView`, a static descriptor (`r`/`o` + symbol + NUL per field) built per instance in
  lowering. Every field is one pointer word (E0872), so field i = word i. Alternative: wait for `reflect` (ROADMAP
  Rhift L-7).
- D-C336 (H9.2b) `@link::name` on fields of a `c struct` only (new `CField` target); a plain struct / c union field
  is E0801.
- D-C337 (H9.2b) `resolve_table` lookup = `&mut FnMut(const c_char*): void*?` (names point into the static
  descriptor, NUL-terminated); a missing required field is `missing` with an empty `os_message` (a resolver gives no
  text). `load_table` takes `self: Library` (call as `(move lib).load_table<T>()`).
- D-C338 [L] (H9.3b) **Overruled (user 2026-11-25) -> safe calls on `Com<X>`, implemented H9.3e (`### COM` "Safe calls", D-C352..D-C356); the text below is the old rule.** Wrapper methods live on the interface struct (`X.Method`, reached as `com.get().Method()`),
  not on `Com<X>`: methods are defined in the type's own module, and `Com<T>` is std's. IIDs are `fn X.iid()`
  (composite constants not implemented), the `com::Interface` conformance carries them. Every wrapper is
  `pub unsafe fn` (fix round 1): the interface is a public-field `c struct` safe code can forge and a raw pointer
  argument is the C method's contract (spec section 14: a safe wrapper is a reviewed contract); safe `Com<T>` /
  `Slice` wrappers wait for H9.3a slice 2.
- D-C339 (H9.3c) Apartment / object creation (`CoInitializeEx`, `CoCreateInstance`) in `std::os::windows::ole`, linked by
  an explicit `--link-lib=ole32`; `std::os::windows::com` itself links nothing (pay for what you use; ole32 is not a default
  library).
- D-C340 (H9.3b) A slot bind-c cannot type (an unbound record by value; anonymous members bind since D-C375) stays `void*?` with a skip
  line, never dropping the interface (every slot is one pointer); a pointer to such a record inside a COM slot /
  wrapper becomes an untyped pointer.
- D-C341 (H9.3b) IIDs come from `DEFINE_GUID(IID_X, ..)` expansions and a raw-text `MIDL_INTERFACE("uuid") X` scan
  of the bound files (wincodec.h / objidlbase.h declare IIDs only there); two different values for one name drop the
  IID (skip line), never guessed.
- D-C342 (H9.3b) Member-form and `RetVal` results go through `memory::Uninit<R>` (SDK records have padding, so
  `zeroed` does not apply); `RetVal` = the SDK's explicit `R* (X*, R* RetVal)` form, detected by that name.
- D-C343 (H9.3b) Out-parameters: trailing `REFIID, void**` -> generic `<U: com::Interface>` returning `Com<U>`;
  trailing `Y**` (Y has an IID, inner pointer not const) -> `Com<Y>`; `Y* const*` is an input array, and a
  slot parameter with a sized SAL contract (`_Out_writes_(n)` / `_In_reads_(n)`) is an array too: that method
  keeps raw parameters. An overlay entry naming no bound function / parameter / interface / method is a skip
  line (`overlay <name>: ..`), never silently dropped.
- D-C344 (H9.3b) Binding all of windows.h next to std collides with std's kernel32 declarations (E0611); until
  identical C redeclarations are allowed (R5.10 carry), COM programs bind the COM headers only (debt row).
- D-C345 (H9.6) `[out] BSTR*` wrappers adopt the string into `Bstr` before checking the HRESULT: a callee that
  fails but still allocates is freed, never leaked; success with null = empty `Bstr` (not E_POINTER, BSTR null is
  a valid empty string). `BSTR` params are `&bstr::Bstr` (caller keeps ownership, IDL `[in]` rule).
- D-C346 (H9.6) Shipped std modules name their OS import libraries in a fixed compiler table (`module_system_links`),
  not via a source annotation: std-only, no user-visible syntax; a `@link::lib` row can replace it if user modules
  ever need the same (alternative: keep `--link-lib` by hand, rejected: raw E9002 on a forgotten flag).
- D-C352 (H9.3e) Interface structs are sealed plain structs (private `lpVtbl` + zero-sized `com::Sealed` with a
  destructor -> not Copy), not `c struct`s. Alternatives rejected: `c opaque` (no `&T`, no conformance list:
  checker work), a `c struct` (always Copy; no destructor allowed, E0609), methods on `Com<X>` (one instance of a
  generic cannot conform alone, E0102).
- D-C353 (H9.3e) `com::Interface` is an `unsafe interface`: a safe `impl` would let `cast<Fake>().get()` read a user
  struct over any COM object.
- D-C354 (H9.3e) Safe wrapper = every parameter safe-typed; SAL `_In_` / `_In_opt_` / `_Out_` / `_Inout_` on a
  pointer to a pointer-free `T` (or a bound interface) is the proof; everything else keeps the wrapper `unsafe`
  (no per-method guessing). A pointer-free `T` holding a `c enum` or `bool` trusts the callee to write a valid
  value (C API contract, as for return values). Exception: a character / 1- or 2-byte integer pointee is never
  proved, in any direction (string buffer, e.g. `__RPC__in LPCWSTR`, `__RPC__inout LPWSTR`; D-C361): the wrapper
  stays `unsafe` until a later step maps such parameters to a string borrow type. Verifier round: SAL is a
  necessary, not a sufficient, proof; D-C358..D-C360 list where it understates.
- D-C355 (H9.3e) Overlay `[[unsafe]]` entries (`interface`, `method`) keep a proved wrapper `unsafe`: the binding
  config is the reviewed contract (spec section 14) and names the exceptions; unknown names are reported like
  `[[status]]`. The overlay can only narrow a proof or state facts bind-c cannot see (`[[single]]` D-C359,
  `[[address]]` D-C360); no entry turns an address-like or sized parameter safe. The SDK leg ships
  `tests/bind_c/sdk/com-overlay.toml` (`[[address]]` `D3D12_CPU_DESCRIPTOR_HANDLE`,
  `D3D12_GPU_DESCRIPTOR_HANDLE`, `D3D12_GPU_VIRTUAL_ADDRESS`; `[[unsafe]]` `IClassFactory.CreateInstance`,
  `ICallFactory.CreateCall`, `IPSFactoryBuffer.CreateProxy`, the aggregation methods D-C362 already catches by
  name). The one widening key is `[[addref]]` (D-C363): it vouches for a callee's refcount discipline, which
  bind-c cannot see; it never widens anything else (an aggregation outer stays raw under it). A pointer the
  callee keeps past the call without AddRef was first handled here as a rule-or-`[[unsafe]]` exception; D-C363
  inverts that for interface borrows (default `unsafe`, overlay vouches).
- D-C356 (H9.3e) `_Out_ T*` maps to `&mut T` (caller passes an initialized value), not `&mut Uninit<T>`: simpler
  call sites; the cost is one zero-init per call.
- D-C357 (H9.3e) MIDL-generated headers (wincodec.h, objidlbase.h) annotate slots with `__RPC__in` / `__RPC__in_opt`
  / `__RPC__out` / `__RPC__inout(_opt)` (rpcsal.h), not SAL: bind-c reads those five unsized names as their SAL
  meaning, for COM wrapper proofs only (free-function contracts unchanged: no SDK golden churn). Sized
  `__RPC__*_ecount*` forms are not read, so they keep the raw parameter. `__RPC__deref_inout[_opt][_string]` (MIDL
  `[in, out] BSTR*`) is read only as the Text guard (the caller string goes in), never as a proof.
- D-C358 (H9.3e verifier) Any sized annotation on a parameter (SAL `reads` / `writes` / `updates` / `cap` / `count`
  forms, MIDL / SAL 1 `__*ecount*` / `__*bcount*`) = an array: never proved, and never the trailing `Com<Y>` /
  `Com<U>` / `Bstr` slot (wincodec.h `SetColorContexts(cCount, __RPC__in_ecount_full(cCount) IWICColorContext**)`
  was a safe `Com<IWICColorContext>` result: the callee read `cCount` pointers from one slot). Trailing result
  forms also need an explicit single-element out annotation (`_COM_Outptr_*`, `_Outptr_*`, `_Out_[opt_]`,
  `__RPC__deref_out[_opt]`); unannotated -> same API, `unsafe fn`. Alternative rejected: treat unannotated as
  single (the MIDL / SAL headers always annotate real out slots; a bare `Y**` is unknown).
- D-C359 (H9.3e verifier) A count-like integer parameter (heuristic in `### COM` safe calls) makes every
  non-interface pointer of that method unproved; overlay `[[single]]` (`interface`, `method`, `param`; typos
  reported) proves one. SAL `_In_opt_ const T*` understated d3d12.h `OMSetRenderTargets`' descriptor array.
  Deliberately over-broad (`Add(n, _Out_ int* total)` needs `[[single]]`); alternatives rejected: trust SAL
  (unsound), per-method allowlist without a heuristic (a new SDK method would be safe by default).
- D-C360 (H9.3e verifier) Address-like values (integers holding a CPU / GPU address; name / sole-field /
  overlay `[[address]]` rule in `### COM`) are not pointer-free: a wrapper taking one by value, by pointer or
  inside a record stays `unsafe` (`CreateSampler(desc, D3D12_CPU_DESCRIPTOR_HANDLE)` = arbitrary CPU write,
  `CreateConstantBufferView` = GPU VA). No overlay key turns them safe; a later step may add typed descriptor
  handles proved by the heap that made them.
- D-C361 (H9.3e verifier) The character / 1- or 2-byte pointee guard applies in every direction (`_Out_` /
  `_Inout_` / `__RPC__inout LPWSTR`, `char*` were `&mut u16` / `&mut c_char`, a one-element borrow the callee
  writes a string through).
- D-C362 (H9.3e verifier 2) A COM aggregation outer (controlling unknown) is never a proved borrow. The inner
  object keeps `pUnkOuter` WITHOUT AddRef (aggregation rule: an AddRef would make a cycle), so safe
  `IClassFactory.CreateInstance<U>(Some(outer))` -> drop the outer -> `inner.cast<IX>()` called into a freed
  outer. Rule: an interface parameter whose name contains (case-insensitive) `outer`, `ctrlunk`, `unkcontrol`
  or `controlling` keeps the raw pointer -> `unsafe fn`; deliberately loose (a false hit only costs `unsafe`).
  The SDK overlay also lists the hits (`IClassFactory.CreateInstance`, `ICallFactory.CreateCall`,
  `IPSFactoryBuffer.CreateProxy`); ocidl.h `IClassFactory2.CreateInstanceLic` has the same contract (not in the
  SDK leg's headers; the name rule covers it). Alternative rejected: overlay entries only (a new SDK aggregation
  method would be safe by default). Superseded in part by D-C363: the premise "other retained interface
  parameters are AddRef'd per COM rules, borrow stays proved" was wrong (D3D12 command lists); the outer rule
  stays, and holds even under `[[addref]]`.
- D-C363 (H9.3e verifier 3; user-review) Interface borrows are default-deny. Verifier 3 proved on WARP that D3D12
  command lists keep interface pointers WITHOUT AddRef: safe `list.SetPipelineState(pso)` / `CopyResource` /
  `EndQuery` / `ExecuteBundle` / `Reset(alloc, pso)`, then drop -> debug layer msg 921 "object referenced in the
  command list being closed was deleted" = use-after-free in safe code. Premise change: D-C354 / D-C362 assumed
  COM rules make any retaining callee AddRef, with name rules for the exceptions; but retention (and whether it
  is counted) is never visible in a header, and each verifier round found a new uncounted case. Rule: a wrapper
  with any non-`self`, non-out interface parameter (`&X` / `(&X)?`) is `pub unsafe fn` (types unchanged) unless
  overlay `[[addref]]` vouches (`interface`, `method` or `*`, required `reason` = the citation; duplicates
  refused, entries that vouch for nothing reported). The SDK overlay lists only cited families: DXGI
  `CreateSwapChainForComposition` / `ForCoreWindow` (IDXGIFactory2/3/4; the swap chain hands `pDevice` /
  `pWindow` / `pRestrictToOutput` back AddRef'd), WIC `CreateDecoderFromStream` (IWICImagingFactory / 3),
  `IWICBitmapDecoder.Initialize`, `IWICBitmapEncoder.Initialize`, `IWICStream.InitializeFromIStream`; never D3D12
  command lists / queues / `CreateCommandList` (comment in the file). `IConnectionPoint.Advise` qualifies but
  ocidl.h is not in the leg. Alternatives rejected: per-method `[[unsafe]]` hunting (unsound by default for every
  unknown method); a lifetime-carrying `Com` borrow tied to the callee (needs region typing across COM objects,
  and the GPU side outlives any Crux scope: fence-bound, so a later typed D3D12 layer, not bind-c).
- D-C370 [L] (RF1.g, Rhift F-010) `memory::c_zeroed<T>()`, a second builtin next to `zeroed`, not a relaxed
  `zeroed`: Plain stays the bound for byte views / bitcast (padding must not be read), while C out-structs only
  need "all-zero bytes are a valid T". Allowed: numbers, Simd, bool / char, nullable raw / C fn pointers (zero =
  null), c enums (open), c unions, arrays, records of those, padding anywhere. Refused (E0832, names the field):
  non-null `T*` / fn pointers (zero breaks the non-null niche), references, owners, native enums, destructors,
  type params. A non-null handle field (`VkCommandBuffer`) -> use `T?` in the binding or `Uninit<T>`.
- D-C371 (RF1.g, Rhift F-006) The same `extern C fn` symbol in two modules is one import when the resolved
  signatures match: convention, variadic, `never`, arity, each type exact except raw / nullable / C fn pointers,
  which are one C pointer each (`free(p: u8*)` in std::sys::posix == `free(p: void*?)`). Any other difference ->
  E0611 naming the first module. Same module twice stays E0101; a definition (`export C fn`) never unifies.
  Picked over a std::ffi `free` / `malloc` export: works for every libc symbol, not just those two.
- D-C372 (RF1.k, Rhift F-019) bind-c `.bind-c.toml` `key` = content only: generator, target, module, header name,
  root count, defines, overlay, libclang file size, each input's root index + relative path + digest. Absolute root
  paths and libclang path / mtime dropped, so a temp umbrella dir or another machine gives the same key; a moved
  tree with the same bytes is now a cache hit (the output carries no paths).
- D-C373 (RF1.k, Rhift F-018) `Handle*` out-params: `Uninit<Dev>.new()` + `slot.as_mut_ptr()` (a `Dev*`, also
  passes as `Dev*?`) + `unsafe slot.assume_init()` is the one way; no implicit `(T*?)*` -> `T**` coercion (it would
  hide a null in a non-null `T*` slot that later Crux reads trust). `p.cast<Op>()` to a `c opaque` pointee is
  allowed (forms `Op*`, needs no size; F-014); read / write / `*p` of it stay E0607.
- D-C374 (RF1.m, Rhift F-026 / F-027) bind-c: 64-bit integer constants (`long long`, and `long` on LP64) bind as
  fixed-width `u64` / `i64`, not `c_ulonglong` / `c_ulong` (Win64 `long` stays `c_long`: 32-bit). C `T* const*`
  (and `T* const p[]`; clang puts the element's const on the array type) binds as `const (T*)*`, which `T**`
  reaches by the one-level `T*` -> `const T*` rule; before, the parens were missing (`const T**` = C `const T**`)
  or the const dropped. `T**` -> `const T**` stays E0102 (C refuses it too: it would store a `const T*` through
  `T**`). Array params keep element const (`const float a[4]` -> `(const f32*)?`).
- D-C375 (RF1.e, Rhift F-008) bind-c C11 anonymous members: `union { .. };` / `struct { .. };` inside record `R`
  binds as a generated `c union` / `c struct` `R_N` (N = 0, 1, .. in member order; nested: `R_0_0`) in a field
  `anonymous` / `anonymousN`, at clang's offset of its first leaf field; a named field of an unnamed record type
  (`struct { .. } VertexBuffer;`, arrays too) binds that record as `R_field`. Every record still replays
  clang's size / align / offsets. Access is `b.anonymous.Transition` (no C-style member flattening: one
  explicit path, no name lookup through members). D3D12_RESOURCE_BARRIER / TEXTURE_COPY_LOCATION /
  ROOT_PARAMETER / CLEAR_VALUE bind; `ResourceBarrier(pBarriers)` is typed `(const D3D12_RESOURCE_BARRIER*)?`.
  A `#pragma pack` union stays skipped (`@layout::packed` is struct-only, E0801; debt row). bind-c
  `generator_version` 4 (RF1.m + RF1.e output changes invalidate cached bindings).
- D-C386 (RF2.d.4, Rhift F-032) overlay `[[status]]` `B.M` also marks `D.M` on every bound interface `D` whose
  vtable starts with `B`'s whole slot list (C-mode COM headers flatten inheritance: `IDXGISwapChain3Vtbl`
  repeats `IDXGISwapChainVtbl`), so one entry on the declaring interface covers `IDXGISwapChain1..4.Present`.
  Same-named slots on an unrelated vtable keep `com::require`. The key stays a `[[status]]` table (D-C72), not a
  per-method `status = true` flag: the overlay names methods by `interface` + `method` already. F-029 (same step):
  the D-C354 / D-C360 pointer-free walk visits C11 anonymous members (RF1.e `R_N`; a union is never pointer-free).
  `generator_version` 6.
- D-C398 (H9.3d) Crux-implemented COM objects. Generic `c struct` allowed (field-order C layout of the substituted
  fields; a bare `T` field = its argument's layout); no generic `c union` / distinct, no layout annotations or
  bit-fields on one (E0609), and an instance never crosses C by value. `com::Object<V, T>` = `{ lpVtbl: const V*,
  refs: u32 (atomic), vtbl: V, value: T }`, one allocation, interface pointer = object address; the vtable lives
  in the object (no generic statics yet; static per-T vtable = debt). `T: Share + Transfer` (slots run on any
  thread, last Release drops anywhere). Boundary checks abort (no wrap to freed memory): AddRef from 0, count at
  2^31 - 1, Release at 0 (also from the value's destructor). QI: null `ppv` = E_POINTER, nothing written; null
  `riid` = null written + E_POINTER; IUnknown + the interface + bases = same pointer AddRef'd; else null +
  E_NOINTERFACE. Panic in a slot aborts (N26, spec "Panics abort"). bind-c `--com-implement X` (opt-in per
  interface: all-interface generation measured 2.9 -> 5.7 MB SDK binding, check 18.6 s -> 51 s; IStream alone
  within noise) emits `XImpl` (slot methods with raw C params), `X_impl_<Slot><T>` thunks, `X.implement(value)`;
  bases for QI (listed per D-C399) = bound interfaces with own slots whose slot list prefixes X's (never an IUnknown-only marker like
  IAgileObject: its IID promises behaviour). `com::new_owner(value)` = IUnknown-only owner (Ptah P-006 DirectWrite
  `referenceKey` owner). `generator_version` 7.
- D-C399 (H9.3d review) QI bases are listed, not inferred: `--com-implement X:Base1,Base2`; each base must still
  be a bound interface with an IID and own slots prefixing X's (else X gets no server, reported skip). Unlisted
  same-shape interfaces never answer S_OK (C vtables carry no base list). Alt: keep slot-prefix inference.

## Implementation notes
### H9.1 (h9-1: e93bd029, f4ce38cf)
- Parser: `...` last in `extern C fn` params and in `extern C fn(..)` pointer types (D-C78); E0871 on definitions,
  `export C fn`, native fn types, not last. Calls lower to `call <ret> (<fixed>, ...) @f(..)`; E0870 promotion table
  as D-C66 (integer literals -> `c_int`). Fix hints spell typed `let` / `.repr()`, not `as` (N4 / N5).
- Twins: ctest `c-variadic-twins` (printf / snprintf / va_list C callees, O0 + O2, N7 5 doubles win64, N8 9 doubles
  sysv) Windows + Linux; `c-variadic-ir` vs `clang -S -emit-llvm` on 6 profiles (`crux-c-abi-probe --calls`).
- Type-argument scan (parser + fmt-cx) accepts `extern C fn(A, ...)` (`lib.symbol<extern C fn(c_int, ...): c_int>`).
### H9.2 (h9-1: 4f2496fe, dc3df930)
- `stdlib/std/dylib.cx` (one file; OS calls in `std/sys/windows.cx` / `posix.cx` "Dynamic libraries" sections, not
  separate `sys/*/dylib.cx` files). `Symbol<F>` = `ref struct` holding `&Library` (N16 = E0202); `Loaded<T>` owns
  table + library, `fns(): &T from self` (N20 = E0202).
- Search: Windows `LoadLibraryExW` with `LOAD_LIBRARY_SEARCH_SYSTEM32` (+ `DLL_LOAD_DIR` for absolute); Linux
  `dlopen(RTLD_NOW | RTLD_LOCAL)` after `dylib_search_path_safe` (`:` and `;` split, empty / non-`/` element =
  unsafe, empty whole value = safe); macOS fixed list. `dlerror` cleared before `dlsym`.
- Fixes on the way: fn-pointer instance mangling dropped the parameters (`canonical_type_text`, E9000 when two
  pointer signatures met); POSIX `open` is now the variadic import (debt R6a.4ab row ticked).
- Tests: ctest `std-dylib` (C library built by clang, no CRT; Windows + Linux, O0 + O2): load / call / close
  (delete-after-drop proves FreeLibrary), N13 / N14 (planted in cwd + PATH) / N15 (6 unsafe `LD_LIBRARY_PATH`
  values) / N18, N19 tables + fake `vkGetInstanceProcAddr`; `test_std_dylib` E0872 rows, N16, N20.
- Security review (D-C68 boundary): names bounded by their own length, NUL refused before any OS call (no
  truncated lookup); OS text copied into fixed buffers; current directory never searched (Windows flags, Linux
  env check, macOS absolute candidates); `exe_path` buffer doubles to a 32768-unit / 64 KiB cap. Each mitigation
  mutated once and its test went RED (N13 absolute check, N14 SYSTEM32 flag, N15 env check, N18 NUL check).
- Pay-for-what-you-use: hello `--release` 156672 bytes before and after.
### H9.3 (h9-3: a 122bdb0c, c 13707eb7, b 845fa4eb + 6be40b90; d carried)
- H9.3a overlays: see the section above (SAL, vk.xml via scripts/vk_overlay.py, overlay TOML, manifest contracts).
- H9.3c `stdlib/std/win/com.cx`: `Guid`, `HResult` (distinct i32, `message` via `sys::error_text`), `Interface`,
  `IUnknown`, `Com<T>` (from_raw / into_raw / as_raw / get / clone / cast / adopt_out / adopt_ptr, drop =
  Release; Share / Transfer exactly when `T` is), wrapper helpers (`require`, `status`, `this_ptr`, `void_slot`,
  `out_slot`). `stdlib/std/win/ole.cx`: `initialize(): Apartment` (drop = CoUninitialize), `create_instance<U>`.
- H9.3b `crux bind-c --com` (windows targets only; others refused, nothing written): `XVtbl` slots with non-null
  `this`, member-form aggregate results (D-C71), `X impl com::Interface` + `fn X.iid()` when an IID is known
  (D-C341), overlay `[[interface]]` share / transfer citations -> `X impl unsafe Share / Transfer` (D-C75), overlay
  `[[status]]` -> `HResult` value (D-C72), wrapper shapes per D-C343, layout-only slots per D-C340.
- Tests: ctest `std-com` (C twin refcounts, N21-N24, E0863 negatives, ole32 leg: CO_E_NOTINITIALIZED, WIC
  factory, bogus CLSID), `bind-c-com` (golden, conflicting / malformed IIDs, layout-only + untyped slots, C++
  virtual-method twin = MSVC member ABI incl. 8 B `Pair` and 56 B `Desc`, O0 + O2), `bind-c-com-sdk` (real
  d3d12.h / dxgi1_4.h / wincodec.h: WARP device, GetAdapterLuid == DXGI LUID, CreateCommittedResource + 56 B
  GetDesc, WIC PNG decode through a memory IWICStream cast to IStream, O0 + O2).
- Security review (header text = untrusted): DEFINE_GUID exactly 12 args, `IID_` identifier, each part a literal in
  range; MIDL_INTERFACE uuid exactly 36 chars with fixed dashes + hex digits, identifier <= 256 bytes, files read
  through `read_bounded`; conflicts drop the IID. Mutations: hex check off -> "malformed uuids" RED; conflict rule
  off -> "conflicting DEFINE_GUID" RED.
- Fixes on the way: C11 typedef restatements compare canonical types (`LANGID` = `USHORT` / `WORD`).
- H9.3d (Crux-implemented objects, N25 / N26, WIC consuming a Crux IStream, spec rule 2 sentence) carried: needs
  H6.1 (debt row). h6-1b slice 1 done: generic body form (`extern <abi> fn f<T>` / methods of generic types, one
  `linkonce_odr hidden` thunk per instance with its convention, bare `T` in the signature = E0609), named by
  `f<T>` values (codegen-control.md H6.1c, D-C369), spec rule 2 sentence; test_compiler
  `test_generic_abi_body_form_run`. Slice 2 (h9-3d2, D-C398) done: generic `c struct` lift, `com::Object` /
  `new_object` / `new_owner` (std com.cx), bind-c `--com-implement` servers. Tests: test_compiler
  `test_com_objects` (refcount, QI N25 incl. null riid / ppv, drop on last Release; aborts: overflow, AddRef on 0,
  Release on 0, panic in a slot N26), `test_c_struct_decls` (generic layout run + rejects),
  `test_interface_requirement_fn_and_opaque_params` (checker fixes on the way: bound requirement fn-type params
  lost -> crash; `O*?` opaque pointee -> E0607); bind-c-com (C++ twin drives a Crux ICounter through the MSVC
  member ABI incl. hidden RetVal; opt-in / skip legs); bind-c-com-sdk (WIC CreateDecoderFromStream decodes the PNG
  through a Crux IStream; QI IUnknown / ISequentialStream / IStream same pointer, other IID E_NOINTERFACE + null).
  Left (debt rows): static per-T vtable, `XImpl` methods cannot reach their own interface pointer (Clone / QI-like
  slots), SAL-proved safe `XImpl` params, generic-thunk check cost (~8 ms each).
- Pay-for-what-you-use: hello `--release` 156672 bytes before and after.

### H9.3e safe `Com<X>` calls (h9-6)
- bind-c `--com`: sealed `pub struct X impl unsafe com::Interface { lpVtbl; com_seal: com::Sealed; }` with a
  generated `/// Invariant:`; `com_param` proves each parameter (D-C354 / D-C357) -> `pub fn`, else `pub unsafe fn`;
  overlay `[[unsafe]]` (D-C355, typos reported). std::os::windows::com: `Sealed`, `unsafe interface Interface`, sealed
  `IUnknown`, `opt_ptr` / `opt_this`.
- Tests: `bind-c-com` MAIN calls every proved wrapper in safe code (O0 + O2); RED: unproved raw call E0830, forged
  literal E0111, copy-out `*c.get()` E0205, safe `impl com::Interface` E0422; `__RPC__` + sized + unannotated
  fixture slots; `[[unsafe]]` + typo. `bind-c-com-sdk`: WARP + WIC with only free functions,
  `InitializeFromMemory` (sized) and `CreateCommittedResource` (union clear value) in `unsafe`; std-com twin sealed.
- Verifier round (D-C358..D-C361): `slot_sized` also sees MIDL / SAL 1 sized names and gates every parameter;
  trailing result forms need `slot_single_out`; `count_name` + overlay `[[single]]`; `address_like` (in
  `pointer_free`) + overlay `[[address]]` (unreached entries reported); char guard all directions. Fixture
  `com-unsound.h` + `com-unsound-overlay.toml` (20 shapes, all safe on the old code); `com.h` annotates its
  trailing slots, `com-overlay.toml` `[[single]] ICounter.Add.total`. SDK leg (d3d12 + dxgi1_4 + wincodec,
  `tests/bind_c/sdk/com-overlay.toml`): non-generic safe wrappers 1306 -> 1115 of 2629 (`^pub fn X.M(self:`);
  `SetColorContexts` x2, `OMSetRenderTargets`, `CreateSampler`, `CreateConstantBufferView`,
  `CopyDescriptorsSimple` asserted `unsafe`; no safe wrapper takes a descriptor handle / GPU VA. WARP + WIC run
  needed no new `unsafe` blocks.
- Verifier round 2 (D-C362): `aggregation_outer_name` in `com_param` keeps an aggregation outer interface raw.
  Fixture `com-unsound.h` +9 slots (8 outer spellings, all safe on the old code; 1 ordinary interface
  stays proved). SDK overlay `[[unsafe]]` x3; SDK leg asserts them `unsafe` and that no wrapper borrows an outer.
  Safe wrappers 1382 -> 1380 (non-generic 1115 -> 1114: `ICallFactory.CreateCall`; generic 267 -> 266:
  `IClassFactory.CreateInstance`; `IPSFactoryBuffer.CreateProxy` was already `unsafe`: raw `ppProxy` / `ppv` out slots).
- Verifier round 3 (D-C363): `ComParam.borrow` + `addref_vouched` in `com_wrapper`; overlay `[[addref]]`
  (`interface`, `method` | `*`, `reason`; duplicate / missing reason / bad method refused, unused reported).
  Fixture `com-unsound.h` + `Keep` / `KeepOpt` / `Use` (unvouched -> `unsafe`, same types), `Advise` (per-method
  entry -> safe), `IVouch` (`*` -> safe, its aggregation `Outer` still raw); `com-sized.h` `IBuf.Pick` -> `unsafe`.
  SDK leg asserts `unsafe` for 13 command-list / queue / `CreateCommandList` / `CopyTileMappings` methods and no
  safe command-list / queue method borrowing an `ID3D12*`. Safe wrappers (`^pub fn X.M(self: &`) 1380 -> 1043
  without overlay -> 1054 with the SDK `[[addref]]` (11 entries restore 11 wrappers; an all-`*` probe shows 337
  restorable, the rest stay `unsafe` by design). WARP + WIC run unchanged (`CreateDecoderFromStream` vouched).

### H9.6 Win / Linux phase end (h9-6: 6831d436, bcc142e9, afee9b15, 96fc11f7, nits + H9.3e)
- H9.3 Bstr part: `stdlib/std/win/bstr.cx` `Bstr` (SysAllocStringLen / SysFreeString; null = empty, embedded NULs
  kept, `units` / `view` / `to_string`, `from_raw` / `into_raw` / `as_raw` / `out_slot`). bind-c `--com`: `BSTR`
  param -> `&bstr::Bstr` (`as_raw()`), trailing `BSTR*` / `LPBSTR` of an HRESULT slot -> `bstr::Bstr` result,
  adopted before the HRESULT check (D-C345); 2-byte `wchar_t` -> `u16`. Test: `bind-c-com` IText C++ twin through
  real oleaut32: embedded NUL, null in / out, E_FAIL, LPBSTR, 20000 x 16 KiB round trips with private commit
  growth < 32 MiB, O0 + O2.
- System import libraries (debt H9.3c ole32 row): `module_system_links` fixed table in `src/modules.cpp`
  (std.os.windows.ole -> ole32, std.os.windows.bstr -> oleaut32; Windows only), appended once after `--link-lib` names (D-C346).
  Shipped std only (the table is consulted for shipped std modules), so a user module cannot pull a library in.
- Security review (untrusted: header text, overlay TOML, vk.xml, dylib names):
  - Overlay TOML: 8 MiB file, 262144 entries per array, 1024-byte strings, control chars, unknown keys, duplicates
    -> refused, nothing written. One-over tests added for citation length, name length, entry count (the bounds
    that had none).
  - vk.xml (`scripts/vk_overlay.py`): DOCTYPE / ENTITY refused, 64 MiB, depth 64, 4 Mi elements; one-over test
    added for the element count.
  - COM header scan: DEFINE_GUID / MIDL_INTERFACE bounds + mutations tested in H9.3 (no change).
  - Dylib: N13-N18 (planted bare names, relative / empty `LD_LIBRARY_PATH`, interior NUL, empty name, `..`) cover
    D-C68; no new finding.
  - Bstr: prefix read only for non-null pointers the type owns; `from_units` bounds len to u32::MAX before the
    allocator call (debt row: that path untested, needs 8 GiB).
- Debt rows tagged H9.6: ole32 link fixed; anonymous struct / union members + free-function wrappers / SDK
  `IUnknown` / `_COM_Outptr_opt_` routed to H9.3a slice 2 (G1 calls them raw; no wrong-ABI path).
- Rhift H9 needs: H9-1, H9-3, H9-4 met; H9-2 met for G1, typed wrappers + D-C238 conventions = H9.3a slices 2 / 3.
- Manual: chapter 25 "Native interop" (COM, Bstr, bind-c `--com`, overlays); ch. 13 E0870-E0872 rows already
  present (H9.1 / H9.2, linked to ch. 17).
