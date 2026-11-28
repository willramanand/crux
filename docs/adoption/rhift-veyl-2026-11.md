# Rhift + Veyl adoption guide (2026-11)

(Veyl = the project formerly named Ptah; P-xxx friction ids unchanged.)

For the Rhift agent (`C:\repos\rhift`) and the Veyl agent (`C:\repos\veyl`): what landed in Crux since the last
friction round, and which workarounds to drop. Rebuild `cruxc` / `crux` from cairn `main` after the R9 + H7
merges. Hits below are from a read-only grep of each repo on 2026-11-27 (rhift `2628766`, veyl `e8023ca`);
re-grep before editing. On a new problem: friction row first, never a silent workaround.

## What landed (feature -> where to read)
| Feature | Use | Read |
|---|---|---|
| L-7 `const fn` (scalars, floats, struct / array aggregates, generic `const fn T.of<T>()`, `size_of` / `align_of` / `offset_of`; body in the interface hash) | compile-time tables + layouts: `const K: T = f();`, array lengths, `static_assert`, field defaults | `docs/architecture/rhift-language-needs.md` `## L-7` + slice notes; `reflect struct` + `std::reflect::fields<T>()` |
| H7 SIMD: `Simd<T, N>` (`f32x4` ..), masks, `select`, `shuffle`, reductions, `load` / `store`; GPU layout rows (std140 / std430 / hlsl) | vector math, hit-test sweeps, color packing | manual `24-simd.md` (Operations, Layout, GPU-shared records) |
| H7.4 `@codegen::target_feature("avx2")` + `arch::has_feature("avx2")` (E0851 guard) | per-CPU fast paths with a scalar fallback | manual `24-simd.md` `## CPU features and dispatch` |
| H7.5 `std::arch::x86_64` (SSE..AVX-512) + `std::arch::aarch64` NEON, clang-identical IR | port C intrinsics 1:1 | manual `24-simd.md` `## Vendor intrinsics` |
| H7.8 `std::math::fast` (`sin` `cos` `sin_cos` `tan` `atan` `atan2` `exp` `exp2` `ln` `log2` `pow` `rsqrt` `recip`, f32 + `Simd<f32, N>`, 1-8 ulp, same bits everywhere); `x.atan2(y)` .. on f32 / f64 stay correctly rounded | graphics / animation trig | `stdlib/std/math/fast.cx` header table |
| H7.9 `std::math::linalg`: `Vec2/3/4`, `Vec3A` (16-byte), `Mat3`, `Mat4` (`look_at_rh`, `perspective_rh`, `perspective_infinite_reverse_rh`, `orthographic_rh`), `Quat`, `DVec*` (f64), `IVec*`; `@layout::vec` | camera / transform math (glm twin, perf vs glm measured) | manual `24-simd.md` `## Linear algebra`; std-index `std::math::linalg` |
| byte helpers `u32.from_le_bytes` / `from_be_bytes` / `to_*_bytes` (all ints) | file formats, caches | std-index `std::math` |
| R9 async: `async fn`, `await`, `try await`, `std::task` (`Operation`, `Poll`, `Waker`, `Context`, `Registration`), `OsReactor.block_on`, `timer::sleep`, `LocalExecutor` + `Task` slots (0 alloc per frame), cancel = drop, `gen fn` + `yield` | fence / present / timer / dialog waits as straight-line code; iterators without state structs | manual `26-async.md`; `docs/architecture/async.md` `## Worked examples (step 9)`; runnable `examples/async/frame_loop.cx` |
| H9.3d COM slice 2 `com::Object<V, T>` (Crux-implemented COM servers) | `bind-c --com-implement IFoo` emits `IFooImpl` (slot methods, raw C params) + thunks + `IFoo.implement(value)`; refcount / QI / N26 abort built in; `com::new_owner(value)` = IUnknown-only owner | `docs/architecture/native-interop.md` D-C398 + H9.3d notes; test_com_objects, bind-c-com-sdk (WIC decodes PNG via Crux IStream) |

Async limits today: generic `async fn<B>` = E0901 (await only inside concrete `async fn`s); `LocalExecutor` has no
reactor (OS waits under `OsReactor.block_on`); no `async fn main` (write `block_on(run())`). const fn limits:
`offset_of<T>` over a type parameter = E0834; a const fn call in a struct-field / signature array length (D1076);
`reflect` on generic structs = E0901.

## Friction rows closed (RF2.d / PF1) -> drop the workaround
| Row | Fixed in Crux | Workaround to drop (repo file:line) |
|---|---|---|
| F-029 `[[address]]` taint through synthesized c unions | RF2.d.4 `e1cd1f8b` | rhift `bindings/com-overlay.toml:16` extra `[[address]]` entries -> remove, regen bindings |
| F-030 `B.Device` assoc types in generic struct fields / methods | RF2.d.2 slice 1 | rhift `src/hal/backend.cx:6`, `:111` `box_raw<T>` / `:128` `unbox_raw<T>`, `RawInstance` / `RawDevice` / `RawQueue` -> fields typed `B.Device` .., safe fns |
| F-031 alias to `Flags<E>`: static calls + `.a \| .b` | RF2.d.2 slice 1 | rhift `src/types.cx:128` -> `FeatureSet.empty()` / `.depth \| .stencil` |
| F-032 positive HRESULT status lost | RF2.d.4 `74b2ef4c` (`[[status]]` inherited, D-C386) | rhift `src/hal/d3d12.cx:1897-1916` raw `IDXGISwapChain3Vtbl.Present` -> generated `Present` wrapper returning the status |
| F-033 ICE `no leaves for [N x i8]` (union-bearing struct by value) | RF2.d.1 `f53d83d4`, RF2.d.4 `c6782901` | rhift `src/hal/d3d12.cx:4821` stack barrier batch -> `ArrayList<D3D12_RESOURCE_BARRIER>` by value |
| F-034 cross-package `..` enum default = -1 | RF2.d.1 `fbbaf097` | rhift `src/types.cx:203,233,427,506,547,587,684,705` `.defaults()` ctors; `tests/golden_triangle.cx:129,278` -> `Desc { .. }` |
| F-035 `fn` / `&Fn` over generic params, generic type aliases | RF2.d.2 slice 2 | rhift `src/graph.cx:361` non-generic `GraphPass` thunks -> generic `FrameGraph<B>` with `&Fn(&mut RenderPass<B>, &Resolved)` |
| F-036 mangling collision `ArenaList<&Fn(..)>` | RF2.d.1 `0317434e` | rhift `src/graph.cx:361` single unified `GraphPassFn` -> separate render / command pass lists |
| F-037 `<linear T>` in `replace` / `swap` / `ArrayList` | RF2.d.3 (D1069-D1071) | rhift `src/core.cx:619`, `capi/src/generic_state.cx:158` `Raw*Parts` -> `ArrayList<Buffer?>` etc.; veyl `src/render/rhift_cache.cx:1` same |
| F-038 dep `export C fn` leaked to header / DLL | RF2.d.5 | rhift `src/hal/vulkan.cx:149` `u32` + `(const void*)?` callback -> real Vulkan types (`extern C fn` body, no export) |
| F-039 unguarded `RHIFT_API` macro | RF2.d.5 (`#if defined(_WIN32)`, byte-identical header) | rhift `.gitignore:14` -> commit `capi/include/rhift.h` |
| F-040 no `--deny-panic-from` in `crux` | RF2.d.5 (`crux check/build` flags + `[lib]` fields) | rhift `tools/check-capi-panic.py` synthetic source plan -> `[lib] deny-panic-from = [..]` / `panic-allowlist` in `crux.toml` |
| F-041 `T? = null` field default (struct T) | RF2.d.2 slice 1 | rhift `src/types.cx:820` `OptionalResourceKey` -> `ResourceKey? = null` |
| F-042 cross-package `pub const f32[4]` ICE | RF2.d.1 (no repro on tip, guard test) | rhift `src/types.cx:523-524` `clear_color_unspecified()` -> `pub const CLEAR_COLOR_UNSPECIFIED: f32[4]`; refile with a repro if it still fails |
| P-007 composite constants in field defaults | PF1.c (D-C383) | veyl `src/tree/node_store.cx:200,214,227,348,372,434`, `src/layout/engine.cx:121`, `src/render/desktop_host.cx:182` -> `f32[4] = [0.0; 4]` field defaults, drop `.defaults()` / `.empty()` factories that exist only for arrays |
| P-008 CGU cache stale layout | PF1.a | none in code; drop any `--clean` / cache-wipe habit in scripts |
| P-009 `Slice<StringView>` / `StringView[N]` | PF1.b (D1036-D1039) | veyl `src/input/router.cx:96` -> `StringView[N]` literal |
| P-010 case-insensitive FS lookup (WSL) | PF1.d | none in code; build on `/mnt/c` works |
| P-011 block arms in value `match` | RF2.d.2 slice 2 (D1068; diverging `return` arms) | `var x; match .. { ok(v) => { x = v; } err(e) => { return .. } }` pre-declare pattern -> `let x = match .. { ok(v) => v, err(e) => { return ..; } };` (grep a `var` declared just before a `match` that only assigns it) |
| P-001 borrowing closures in arenas (R4-5 s3) | done `r4-5c` (D1031-D1035) | veyl typed handler ids / `own Fn` kept only for this -> `ArenaList<&Fn(..)>` |
| P-002 `try new`, `Option.ok_or`, R8 rest | RF1.l + R8.8 | veyl `AllocRef.alloc` + `if let` chains -> `try new T { .. }`, `opt.ok_or(e)`; R8 channels / scoped jobs for `Poster` |
| P-005 library output + header | RF2.a / RF2.b | already adopted (veyl capi) |

## Rhift: feature workarounds to grep + replace
- **Blocking fence wait -> `FenceWait` leaf.** `src/hal/d3d12.cx:640-705` `wait_fence_slot` (reset event,
  `SetEventOnCompletion`, `wait_forever` / `wait(timeout)`, re-check `GetCompletedValue`) is already the leaf
  body: make it `FenceWait.poll` (reset -> re-check -> `SetEventOnCompletion` -> `cx.register(&event)` ->
  `pending`), keep the sync fn as `block_on`-free fallback for `timeout_ns` callers. Device-removed
  (`GetCompletedValue() == UINT64_MAX`) -> `ready { GpuError }`. Vulkan `src/hal/vulkan.cx:3058`
  `vk_wait_timeline_value` / `:2371` `device_wait_serial` -> same leaf over an exported semaphore event / fd.
- **Present wait -> `PresentWait` leaf.** `src/hal/d3d12.cx:1786` `GetFrameLatencyWaitableObject` handle and
  `src/hal/vulkan.cx:3208` `swapchain_wait_for_frame` / `:3214` `swapchain_wait_handle` -> `PresentWait` over that
  `WaitHandle`. D3D12: the handle is a semaphore (auto-reset per frame, each satisfied wait consumes one count):
  poll = `wait(0)` -> ready, else register; a fired registration is ready (the reactor's wait consumed the count),
  no reset, no counter. Vulkan: counter body as `FenceWait`. Pattern + runnable loop:
  `examples/async/frame_loop.cx`, async.md `## Worked examples (step 9)`.
- **Hand vertex offsets / strides -> const fn layout.** `samples/vortex_demo/src/main.cx:320-323`
  (`stride: 28`, `offset: 12`), `tests/parity_suite.cx:176-177` -> `const VERTS: VertexLayout =
  VertexLayout.of<MeshVertex>();` built from `memory::offset_of` / `size_of` in a generic const fn (L-7 s6 shape
  test).
- **Hand byte shifts -> byte helpers.** `src/cache.cx:77-80` big-endian read -> `u32.from_be_bytes(bytes)`.
- **Hand COM vtable call** `src/hal/d3d12.cx:1903,1916` -> generated wrapper (F-032 row above).
- No hand vec / mat math in Rhift today; when samples gain cameras use `linalg.Mat4.perspective_rh` etc.
  (`Vec3A` = `Simd<f32, 3>`, 16 bytes; `Vec3` stays 12 bytes).

## Veyl: feature workarounds to grep + replace
- **Scalar vec math -> `linalg` / `Simd`.** `src/render/path.cx:32` `PathPoint` + `:86` `lerp_pt`, `:843`
  `transform_pt` (scale / rotate / translate by hand) -> `Vec2.lerp`, `Mat3` (affine 2D) or `Simd<f32, 2>`;
  `src/render/motion.cx:90` `lerp_rgba` (unpack 4 channels, lerp, clamp, repack) -> `Simd<f32, 4>` lerp +
  clamp (`min` / `max`) then checked `as` to `Simd<u8, 4>`; AABB sweeps (P-003) -> `f32x4` + `any` / `all` masks.
- **Hand atan2 polynomial -> std.** `src/render/path.cx:280-300` `svg_atan_unit` / `svg_atan2` (2e-6 rad) ->
  `y.atan2(x)` (correctly rounded f64) or `fast::atan2` (f32, 3 ulp). `src/render/backend.cx:1000-1001`,
  `src/render/motion.cx:73,247` f64 round trips for `sin` / `cos` -> f32 `fast::sin_cos(x)`.
- **Runtime-built constant tables -> const fn.** `src/render/image.cx:638` `build_fixed_lit_table` / `:647`
  `build_fixed_dist_table` (fixed Huffman, rebuilt per decode) -> `const FIXED_LIT: HuffTable =
  fixed_huff(288);` with `build_huff` as a `const fn` (while loops, array writes; no `fails`: return the table,
  check lengths with `static_assert`).
- **Manual COM vtables (consumer) -> `bind-c --com`.** `src/platform/win32/desktop.cx:739-757` `SLOT_FD_*` slot
  indices + `com_vtbl_slot` for `IFileDialog` / `IShellItem`, `src/platform/win32/dwrite.cx:213,378` IUnknown slots
  -> generated `Com<IFileOpenDialog>` wrappers from `ShObjIdl_core.h` (as Rhift does for d3d12).
- **Manual COM vtables (server)** `src/platform/win32/uia.cx:298-344` (`VtblSimple` / `VtblFragment` /
  `VtblFragmentRoot` / `VtblInvoke` / `VtblToggle`), `src/platform/win32/dwrite.cx:176,191,1505`
  (`DWriteRendererVtbl`) -> regenerate bindings with `bind-c --com-implement` for each server interface (IRawElementProviderSimple / Fragment / FragmentRoot, IInvokeProvider, IToggleProvider, IDWriteTextRenderer), implement the `XImpl` slot methods on your state type, hand out `X.implement(value)`; DirectWrite `referenceKey` owner -> `com::new_owner(value)`. Delete hand vtables, refcount and QI code. Closes P-006. State type must be `Share + Transfer` (slots run on any thread).
- **Async (P-004).** `src/render/rhift_renderer.cx:3648` `swap.wait_for_frame(DEFAULT_WAIT_NS)` -> `await` Rhift's
  `PresentWait` once Rhift ships it; async file dialog = leaf + dialog thread `wake()` (async.md worked examples);
  `src/cli/driver.cx:702` watch loop `thread::sleep` poll -> `await timer::sleep(..)` under `OsReactor.block_on`
  (optional). Keep `core::timers` / `src/behavior/overlay.cx:189-265` tooltip deadlines on the `App` clock
  (deterministic tests); async is for host waits, not the UI timer wheel.

## Round 2 (2026-11-27)
RF2.d.6 slices 1-2 (`rf2e`, `rf2e2`). Rows from the Rhift friction file (2026-11-27); each -> drop the `TEMP WORKAROUND` marker.
| Row | Fixed in Crux | Workaround to drop (rhift file:line) |
|---|---|---|
| F-030 `B.Device` in generic struct fields across modules | `a97fc7f1` instance fields re-projected once conformances register | `src/hal/backend.cx` `RawInstance` / `RawDevice` / `RawQueue` / `RawSwapchain` / `RawCommandPool` / `RawCommandList` + `box_raw<T>` / `unbox_raw<T>` -> fields typed `B.Device` .. |
| F-035 bounded generic alias `type PassFn<B: Backend> = &Fn(&mut Pass<B>)`, Fn-leaf instances | `71dfcb39` (alias bounds checked at each use, spec section 4) | `src/graph.cx` non-generic `GraphRenderPass` / `GraphComputePass` / `GraphCommandPass` + `PassOps` thunks -> generic `FrameGraph<B>` with `ArenaList<PassFn<B>>` |
| F-046 `await` an instance of a generic operation (`FenceWait<B>`) | `e3c7c398` concrete instances await (debug + release) | `src/async_wait.cx` 5 type-erased fn pointers in `fence_wait<B>` -> Rhift may make `FenceWait` / `PresentWait` generic again (`FenceWait<B>` with `B.Device` fields). R9 s5 (`async-generic`): generic `async fn f<B>()` builds and may await `FenceWait<B>` / other generic async fns -> Rhift may drop the concrete-entry-point rule |
| F-045 `type W.T = B.T;` forwarding, `<B.T>` in expression type args | `95b92411` | `struct Fwd<B: I> { inner: B.T; }` 1-field wrappers -> `type Decor.Assoc = B.Assoc;`; `ArrayList<B.T?>.new()` written directly |
| F-031 3+ flag chains, `Alias.empty()` from a module importing only the alias | `f0c42cfb` | `src/types.cx` `feature_set_t0` + `src/hal/null_backend.cx` `let base: FeatureSet = .a \| .b; base \| .c` -> `.a \| .b \| .c`; `FeatureSet.empty()` |
| F-044 linear values in `Mutex<ArrayList<CmdSlot>>` with a `drop fn` | `60764643` (D1092: a `drop fn` struct is not linear through optional linear fields, P0009 drop-glue check; `Mutex` / `InteriorMut` / `AtomicShared<linear T>`, `AtomicShared.into_inner`, `AtomicWeak.release`); `f8a1b1e1` (D1101: their husk instances keep LSP root rechecks incremental) | `capi/src/generic_state.cx` `Raw*Parts` split -> `CmdSlot { cmd: CommandList<B>?; }` + `drop fn` ending it, tables in `Mutex<ArrayList<..>>` |
| F-043 deny-panic-from friction | `583f8242` (D1094 gate ignores P0008 unsafe checks; D1095 project names `mod::fn` / `pkg::mod::fn`, `?:` entries match; D1096 `crux check --profile release`, masked / shift / mod cast fold) | `tools/check-capi-panic.py` -> `[lib] deny-panic-from` + `panic-allowlist`, `crux check --profile release` |
| quirks | `81d4dad7` (D1097 `///` between annotations and an inline `impl unsafe` head; D1098 enum values + `match` in const fn; D1099 `static_assert` on const struct fields / elements; D1100 `if let _ = opt` stays E0102 with a presence-test hint) | `if let _ = opt` -> `if (opt != null)`; enum variants in const fn tables + `static_assert(K.f == ..)` written directly |

## Round 3 (2026-11-28)
RF2.d.7 (`fric-assoc`). Rows from the Rhift friction file (2026-11-28); each -> drop the `TEMP WORKAROUND` marker.
| Row | Fixed in Crux | Workaround to drop (rhift file:line) |
|---|---|---|
| F-049 `type Device: Copy + Share + Transfer;` marker bounds (E0901 / E0205) | `da27f847` (D1103: markers ride on the projection, so `self.raw` reads copy; each binding checked, E0414) | `src/hal/backend.cx` `TEMP WORKAROUND (F-049)` `RawInstance`..`RawCommandList` -> `type Instance: Copy + Share + Transfer;` .. in `Backend`; each backend's `type X.Device = ..;` must now be Copy / Share / Transfer (E0414 names the failing part) |
| F-048 bounded generic alias over a struct with a `B.Assoc` field (E0100) | `a172e47d` module aliases resolve after template bounds | `src/graph.cx` inlined `&Fn(&mut GraphRenderPass<B>, &Resolved)` -> `type RenderPassFn<B: Backend> = ..` (+ compute / command) |
| F-047 `Slice<Self.Assoc>` in an interface method (E0901) | `ecbcc5a7` (D1102: fixed arrays + slices of an associated type in requirements; a bare `Self` element stays E0901) | `Backend.queue_submit_batch` -> `lists: Slice<Self.CommandList>` |
| Veyl: non-capturing literal typed on a generic param (`fn(p: &mut GraphRenderPass<B>, r: &Resolved) {..}`, E0901) | `c6f9d5fc` (the literal is the enclosing fn's own instance, per instance) | `src/render/rhift_renderer_test.cx` dummy `discard w;` captures -> drop them |

## Report back
Per repo: rows dropped (marker gone, tests green), rows kept + why, new friction rows (F-043+ / P-012+) with a
<= 15-line repro. Cairn lead files each new row as RF2.d.N.
