# Native interop: COM, `BSTR` and binding overlays

Chapter 17 covers plain C: `extern C`, variadics (`E0870` / `E0871`), run-time loading with
`std::dylib` (`E0872`) and `crux bind-c`. This chapter covers what sits on top of it on Windows and
Linux: Windows COM objects (`std::os::windows::com`, `std::os::windows::ole`, `std::os::windows::bstr`), `crux bind-c
--com`, and binding overlays that turn SAL / `vk.xml` annotations into pointer contracts.
Objective-C and Blocks (macOS) are not in the compiler yet (ROADMAP H9.4 / H9.5).

## COM references: `Com<T>`

A COM interface is a sealed struct whose first field is the vtable pointer (`lpVtbl`, private) and
whose second is a `com::Sealed` marker: no code outside its module can build one, and it is not
`Copy`, so the only `&T` safe code ever holds is the one `Com<T>.get()` lends from a live object.
It conforms to `com::Interface` (an `unsafe interface`: `impl unsafe` plus a `/// Invariant:`) by
giving its IID. `Com<T>` owns one reference to an object through interface `T`:
`clone()` is `AddRef`, drop is `Release`, and `cast<U>()` is `QueryInterface`, which fails with the
`HResult` (`E_NOINTERFACE`) and leaks nothing either way.

| Call | COM | Notes |
|---|---|---|
| `Com<T>.from_raw(p)` | adopt | unsafe: `p` must carry one reference |
| `c.into_raw()` / `c.as_raw()` | give back / borrow | no Release / no AddRef |
| `c.get()` | `&T` | reaches the generated wrapper methods |
| `c.clone()` | `AddRef` | another owned reference |
| `c.cast<U>()` | `QueryInterface` | `Com<U> fails HResult` |
| `Com<T>.adopt_out(hr, out)` | out-parameter | fails with `hr < 0`, `E_POINTER` on a null success |

`HResult` is `distinct i32` (negative = failure). A generated wrapper fails with it when the code is
negative and drops success codes, except for methods the overlay marks `status`, which return the
success code (`S_FALSE`, `DXGI_STATUS_OCCLUDED`) as the value. A `status` entry on a base
interface's method also covers that method on every derived interface (`IDXGISwapChain.Present`
marks `IDXGISwapChain3.Present` too). `HResult.message()` is the system
text (`FormatMessageW`). `com::check`, `com::require` and `com::status` are the three helpers the
wrappers use:

```crux run expect-exit=0
module native::hresult;

import std::os::windows::com;

fn first_failure(code: i32): i32 fails com::HResult {
    try com::require(code);
    return ok(0);
}

fn main(): i32 {
    let s = match com::status(com::S_FALSE) { ok(v) => v.code(), err(e) => -1, };
    if (s != 1) {
        return 1;
    }
    match first_failure(com::E_NOINTERFACE) {
        ok(v) => {
            return 2;
        },
        err(e) => {
            if (e.failed() && e.code() == com::E_NOINTERFACE) {
                return 0;
            }
            return 3;
        },
    }
}
```

`Com<T>` is `Share` / `Transfer` exactly when `T` is. Interfaces are neither unless the binding
config grants them with an SDK citation (below), because COM threading is a per-interface promise.

## Apartments and objects: `std::os::windows::ole`

`ole::initialize()` joins the thread to the multithreaded apartment and returns an `Apartment`
whose drop is `CoUninitialize` (it never leaves its thread). `ole::create_instance<U>(&clsid)` is
`CoCreateInstance` for an in-process server, asking for `U`'s IID. Importing `std::os::windows::ole` links
`ole32` by itself; a program that only passes `Com<T>` values around links nothing extra.

```crux ignore
let apartment = try ole::initialize();
let factory = try ole::create_instance<IWICImagingFactory>(&clsid_wic_imaging_factory());
let stream = try factory.get().CreateStream();          // safe: proved wrapper
// Safe: the binding's overlay vouches the decoder AddRefs the stream it keeps ([[addref]]).
let decoder = try factory.get().CreateDecoderFromStream(istream.get(), null, options);
var width: c_uint = 0;
var height: c_uint = 0;
try frame.get().GetSize(&mut width, &mut height);       // `__RPC__out UINT*` -> `&mut c_uint`
```

## Strings: `Bstr`

`std::os::windows::bstr::Bstr` owns one `BSTR`: length-prefixed UTF-16 from `SysAllocStringLen`, freed by
`SysFreeString` on drop. A null `BSTR` is the empty string, and embedded NULs are kept (the length
is the prefix, not the first zero). `units()` borrows the UTF-16 units, `view()` checks them as a
`Utf16View`, `to_string()` converts to UTF-8, lossy (U+FFFD per unpaired surrogate). Importing the
module links `oleaut32`.

```crux
module native::bstr_units;

import std::memory::AllocError;
import std::os::windows::bstr::Bstr;

fn units_with_nul(): usize fails AllocError {
    let units: u16[3] = [104, 0, 105];
    let text = try Bstr.from_units(units[..]);
    return ok(text.units().len()); // 3: the NUL is part of the string
}

fn main(): i32 {
    return 0;
}
```

Ownership across a COM call follows the IDL rule: an `[in] BSTR` is the caller's (the callee only
reads it), an `[out] BSTR*` is allocated by the callee and freed by the caller. Generated wrappers
spell both (next section), so neither side frees twice.

## Binding COM headers: `crux bind-c --com`

`--com` (Windows targets only; other targets are refused and nothing is written) reads the SDK's C
declarations (`CINTERFACE`) and emits, per interface `X`:

- `c struct XVtbl` with every slot in vtable order (inherited ones flattened), `this: X*` non-null;
- the sealed `struct X impl unsafe com::Interface { lpVtbl: const XVtbl*; com_seal: com::Sealed; }`
  and `fn X.iid()` when the headers give the IID (`DEFINE_GUID IID_X` or the `MIDL_INTERFACE("..")`
  text; two different definitions drop it rather than guess);
- one `pub fn X.Method(self: &X, ..)` wrapper per slot except the IUnknown three, `pub unsafe fn`
  when a parameter is not proved (below).

| Slot shape | Wrapper |
|---|---|
| `HRESULT M(.., REFIID, void**)` | `M<U: com::Interface>(..): com::Com<U> fails com::HResult` |
| `HRESULT M(.., Y**)` (Y an interface) | `M(..): com::Com<Y> fails com::HResult` |
| `HRESULT M(.., BSTR*)` / `LPBSTR` | `M(..): bstr::Bstr fails com::HResult` (caller owns it) |
| `BSTR` parameter | `&bstr::Bstr` (borrowed, passed with `as_raw()`) |
| `HRESULT M(..)` marked `status` | `M(..): com::HResult fails com::HResult` |
| other `HRESULT M(..)` | `M(..) fails com::HResult` |
| struct result (`GetDesc`, `GetCPUDescriptorHandleForHeapStart`) | `M(..): R` |

A struct result uses the MSVC member-function form (a hidden result pointer after `this`, even for
8-byte structs), which older SDK declarations spell wrongly as a by-value return.

A wrapper is safe to call when every parameter is proved: a pointer-free value (scalar, enum,
struct of them), a `Bstr` or `Com<Y>` form above, or a pointer whose SAL / MIDL annotation names
its use. `_In_ const T*` / `__RPC__in` is `&T`, the `_opt_` forms are `(&T)?`, `_Out_` / `_Inout_ T*`
/ `__RPC__out` is `&mut T` (T pointer-free), and `_In_ Y*` (Y an interface) is `&Y`. Anything else
(a sized buffer `_In_reads_(n)` / `__RPC__in_ecount_full(n)`, an unannotated pointer, a union, a
character buffer such as `__RPC__in LPCWSTR` or `_Out_ LPWSTR`, whose callee reads or writes past one
element) keeps the raw parameter and makes the wrapper `pub unsafe fn`; so does an overlay
`[[unsafe]]` entry. An interface argument (`&Y` / `(&Y)?`) is a borrow only for the call, but a
callee may keep the pointer without `AddRef` (D3D12 command lists record `SetPipelineState(pso)`,
`CopyResource(dst, src)`, `EndQuery(heap, ..)` uncounted: drop `pso` before the list is done and
the GPU reads freed memory). No header shows which callees do, so a wrapper with an interface
argument stays `pub unsafe fn` (same parameter types) unless an overlay `[[addref]]` entry vouches
that the callee AddRefs what it keeps. The caller of such an `unsafe` call keeps the object alive
as long as the callee may use it:

```crux ignore
// SAFETY: `pso` outlives the command list's execution (fence waited below).
unsafe {
    list.get().SetPipelineState(pso.get());
}
```

SAL does not count elements, so two more rules keep a wrapper unsafe:

- a count-like integer parameter (`NumViews`, `cCount`, `nItems`, `BufferSize`) beside a pointer:
  the pointer may be that many elements (`OMSetRenderTargets`). An overlay `[[single]]` entry
  (`interface`, `method`, `param`) states it is one;
- an address-like value (`D3D12_CPU_DESCRIPTOR_HANDLE`, `D3D12_GPU_VIRTUAL_ADDRESS`: a name with
  `HANDLE` / `ADDRESS`, a struct whose only field is an integer `ptr`, or an overlay `[[address]]`
  `type`), by value, by pointer or inside a struct: the callee writes where it points.

A sized out-array (`_Out_writes_(n) Y**`) keeps its raw parameters, and the `Com<Y>` / `Com<U>` /
`Bstr` result forms are safe only when the slot says it is one out value (`_COM_Outptr_`, `_Out_`,
`__RPC__deref_out_opt`). A slot that
cannot be typed (an unbound record by value) stays a layout-only `void*?` field so later slots keep
their offsets.

## Binding overlays

`--overlay FILE.toml` gives facts the C declarations cannot: pointer contracts, COM `status`
methods, and per-interface thread safety. Contracts also come from SAL annotations in the header
(`_In_reads_(n)`, `_Out_writes_(n)`, `_In_opt_`, `_COM_Outptr_`) and from the Vulkan registry
(`python scripts/vk_overlay.py vk.xml vk.toml` turns `len` / `optional` into an overlay). They land
in the `.bind-c.toml` manifest; a header annotation and an overlay entry that disagree are `E0803`.

```toml
schema = 1

[[param]]
function = "draw"
param = "points"
contract = "reads"
len = "count"

[[interface]]
name = "ID3D12Device"
share = "D3D12 docs: the device is free-threaded"
transfer = "D3D12 docs: the device is free-threaded"

[[status]]  # returns S_OK / DXGI_STATUS_OCCLUDED as the value; also IDXGISwapChain1..4.Present
interface = "IDXGISwapChain"
method = "Present"

[[unsafe]]  # the header's annotations under-state this method's contract
interface = "ID3D12GraphicsCommandList"
method = "Close"

[[addref]]  # the callee AddRefs any interface argument it keeps; method = "*" = every method
interface = "IWICBitmapDecoder"
method = "Initialize"
reason = "wincodec.h: the decoder keeps pIStream per the COM default AddRef rule"
```

`share` / `transfer` emit `X impl unsafe Share;` / `X impl unsafe Transfer;` with the citation as
the `///` invariant (`E0863` requires one). `[[addref]]` needs a `reason` (the citation); never
list a callee that keeps pointers uncounted (D3D12 command lists and queues). Entries that name
nothing bound, or a method with no borrowed interface argument, are reported in the output, not
dropped.

Both inputs are untrusted. The overlay reader refuses files over 8 MiB, arrays over 262144 entries,
strings over 1024 bytes or with control characters, unknown keys and duplicate entries.
`vk_overlay.py` refuses DOCTYPE / ENTITY declarations (no entity expansion), documents over 64 MiB,
nesting deeper than 64 and more than 4 Mi elements. Each refusal writes nothing.
