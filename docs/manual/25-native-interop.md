# Native interop: COM, `BSTR` and binding overlays

Chapter 17 covers plain C: `extern C`, variadics (`E0870` / `E0871`), run-time loading with
`std::dylib` (`E0872`) and `crux bind-c`. This chapter covers what sits on top of it on Windows and
Linux: Windows COM objects (`std::win::com`, `std::win::ole`, `std::win::bstr`), `crux bind-c
--com`, and binding overlays that turn SAL / `vk.xml` annotations into pointer contracts.
Objective-C and Blocks (macOS) are not in the compiler yet (ROADMAP H9.4 / H9.5).

## COM references: `Com<T>`

A COM interface is a `c struct` whose first field is the vtable pointer (`lpVtbl`); it conforms to
`com::Interface` by giving its IID. `Com<T>` owns one reference to an object through interface `T`:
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
success code (`S_FALSE`, `DXGI_STATUS_OCCLUDED`) as the value. `HResult.message()` is the system
text (`FormatMessageW`). `com::check`, `com::require` and `com::status` are the three helpers the
wrappers use:

```crux run expect-exit=0
module native::hresult;

import std::win::com;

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

## Apartments and objects: `std::win::ole`

`ole::initialize()` joins the thread to the multithreaded apartment and returns an `Apartment`
whose drop is `CoUninitialize` (it never leaves its thread). `ole::create_instance<U>(&clsid)` is
`CoCreateInstance` for an in-process server, asking for `U`'s IID. Importing `std::win::ole` links
`ole32` by itself; a program that only passes `Com<T>` values around links nothing extra.

```crux ignore
let apartment = try ole::initialize();
let factory = try ole::create_instance<IWICImagingFactory>(&clsid_wic_imaging_factory());
// SAFETY: the arguments satisfy the method's contract.
unsafe {
    let decoder = try factory.get().CreateDecoderFromFilename(..);
}
```

## Strings: `Bstr`

`std::win::bstr::Bstr` owns one `BSTR`: length-prefixed UTF-16 from `SysAllocStringLen`, freed by
`SysFreeString` on drop. A null `BSTR` is the empty string, and embedded NULs are kept (the length
is the prefix, not the first zero). `units()` borrows the UTF-16 units, `view()` checks them as a
`Utf16View`, `to_string()` converts to UTF-8 (WTF-8 for unpaired surrogates). Importing the module
links `oleaut32`.

```crux
module native::bstr_units;

import std::memory::AllocError;
import std::win::bstr::Bstr;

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
- `c struct X impl com::Interface { lpVtbl: const XVtbl*; }` and `fn X.iid()` when the headers give
  the IID (`DEFINE_GUID IID_X` or the `MIDL_INTERFACE("..")` text; two different definitions drop
  it rather than guess);
- one `pub unsafe fn X.Method(self: &X, ..)` wrapper per slot except the IUnknown three.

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
8-byte structs), which older SDK declarations spell wrongly as a by-value return. Every wrapper is
`unsafe`: an interface struct can be forged in safe code and a raw pointer argument is a contract no
header proves. A sized out-array (`_Out_writes_(n) Y**`) keeps its raw parameters. A slot that
cannot be typed (an anonymous union by value) stays a layout-only `void*?` field so later slots keep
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

[[status]]
interface = "IDXGISwapChain"
method = "Present"
```

`share` / `transfer` emit `X impl unsafe Share;` / `X impl unsafe Transfer;` with the citation as
the `///` invariant (`E0863` requires one). Entries that name nothing bound are reported in the
output, not dropped.

Both inputs are untrusted. The overlay reader refuses files over 8 MiB, arrays over 262144 entries,
strings over 1024 bytes or with control characters, unknown keys and duplicate entries.
`vk_overlay.py` refuses DOCTYPE / ENTITY declarations (no entity expansion), documents over 64 MiB,
nesting deeper than 64 and more than 4 Mi elements. Each refusal writes nothing.
