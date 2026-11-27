"""ctest bind-c-com-sdk (H9.3b/c, native-interop.md `### COM`, N10-N12 + N21): `crux bind-c --com`
over the host's real Windows SDK headers (d3d12.h, dxgi1_4.h, wincodec.h; never fetched, never
vendored), then a program through the generated wrappers, O0 and O2:

- D3D12 on the WARP adapter: CreateDXGIFactory2 -> EnumWarpAdapter<IDXGIAdapter>
  (`riid, void**` -> `Com<U>`) -> D3D12CreateDevice -> ID3D12Device.GetAdapterLuid (8-byte
  member-form return) == the adapter's DXGI LUID -> CreateCommittedResource ->
  ID3D12Resource.GetDesc (56-byte RetVal form) == the description it was created from.
- WIC (IIDs only in MIDL_INTERFACE text): CoCreateInstance of the imaging factory, a memory
  IWICStream over an embedded PNG, CreateDecoderFromStream (IWICStream cast to IStream),
  container format == PNG, frame 0 size == the PNG's.
- H9.3d (D-C398): `--com-implement IStream` -> a Crux IStream over the same PNG that WIC
  decodes (CreateDecoderFromStream reads through the Crux Read / Seek / Stat); QueryInterface
  answers IUnknown / ISequentialStream / IStream with one pointer, E_NOINTERFACE + null out else.

A missing SDK or non-Windows host is a printed SKIP, not a failure.

Usage: python -I tests/bind_c/test_bind_com_sdk.py <crux> <cruxc> <work_dir>
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from test_bind_c_sdk import clang_builtin_include, windows_roots  # noqa: E402

HEADER = """#define CINTERFACE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <rpc.h>
#include <rpcndr.h>
#include <unknwnbase.h>
#include <objidlbase.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wincodec.h>
"""

# Only the COM headers are bound (copied into one --include root; the rest of the SDK is a
# --system-include root): binding all of windows.h would redeclare kernel32 functions std
# declares too (E0611 duplicate C symbol; hardening-debt row). Include guards keep the SDK's own
# `#include "unknwnbase.h"` from reopening the system copy.
BOUND_HEADERS = ("unknwnbase.h", "objidlbase.h", "d3d12.h", "d3dcommon.h", "dxgi.h", "dxgi1_2.h",
                 "dxgi1_3.h", "dxgi1_4.h", "dxgicommon.h", "dxgiformat.h", "dxgitype.h",
                 "wincodec.h")

PNG_W, PNG_H = 3, 2


def png_bytes():
    """A 3x2 RGB PNG (one IDAT, filter 0)."""
    raw =b"".join(b"\x00" + b"".join(bytes([40 * x, 80 * y, 200]) for x in range(PNG_W))
                   for y in range(PNG_H))

    def chunk(kind, data):
        return (struct.pack(">I", len(data)) + kind + data +
                struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))

    header = struct.pack(">IIBBBBB", PNG_W, PNG_H, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(raw)) +
            chunk(b"IEND", b""))


MAIN = """module main;

import bound;
import std::atomic::Atomic;
import std::memory;
import std::os::windows::com;
import std::os::windows::com::Com;
import std::os::windows::ole;

fn png(): u8[@N@] {
    return [@BYTES@];
}

fn adopt<T: com::Interface>(hr: i32, out: void*?): Com<T> fails com::HResult {
    // SAFETY: each caller passes the out-pointer of a call that asked for T's IID.
    unsafe {
        return Com<T>.adopt_out(hr, out);
    }
}

// The free functions take raw pointers (not COM methods): the unsafe edges of this test.
fn make_factory(): Com<bound::IDXGIFactory4> fails com::HResult {
    var out: void*? = null;
    let factory_iid = bound::IDXGIFactory4.iid();
    // SAFETY: CreateDXGIFactory2 writes one AddRef'd IDXGIFactory4 pointer or null.
    unsafe {
        let hr = bound::CreateDXGIFactory2(0, &raw factory_iid, com::void_slot(&mut out));
        return adopt<bound::IDXGIFactory4>(hr, out);
    }
}

fn make_device(adapter: &Com<bound::IDXGIAdapter>): Com<bound::ID3D12Device> fails com::HResult {
    var out: void*? = null;
    let device_iid = bound::ID3D12Device.iid();
    // SAFETY: an IDXGIAdapter is an IUnknown; D3D12CreateDevice writes one reference or null.
    unsafe {
        let unknown = memory::transmute<UnknownPtr>(adapter.as_raw());
        let hr = bound::D3D12CreateDevice(unknown, bound::D3D_FEATURE_LEVEL.D3D_FEATURE_LEVEL_11_0,
                                          &raw device_iid, com::void_slot(&mut out));
        return adopt<bound::ID3D12Device>(hr, out);
    }
}

fn make_resource(device: &Com<bound::ID3D12Device>, heap: &bound::D3D12_HEAP_PROPERTIES,
                 rd: &bound::D3D12_RESOURCE_DESC): Com<bound::ID3D12Resource> fails com::HResult {
    // SAFETY: the optimized clear value (a struct with a union, so an untyped pointer) is null,
    // which CreateCommittedResource allows for a texture without render-target flags.
    unsafe {
        return device.get().CreateCommittedResource<bound::ID3D12Resource>(
            heap, bound::D3D12_HEAP_FLAGS.D3D12_HEAP_FLAG_NONE, rd,
            bound::D3D12_RESOURCE_STATES.D3D12_RESOURCE_STATE_COMMON, null);
    }
}

fn zero_desc(): bound::DXGI_ADAPTER_DESC {
    // SAFETY: a C struct of integers and a WCHAR array: all-zero is valid.
    unsafe {
        return memory::zeroed<bound::DXGI_ADAPTER_DESC>();
    }
}

// ok(index of the first failing check), 0 = all pass. H9.3e: the COM method calls are safe code.
fn d3d12(): i32 fails com::HResult {
    let factory = try make_factory();
    let adapter = try factory.get().EnumWarpAdapter<bound::IDXGIAdapter>();
    var desc = zero_desc();
    try adapter.get().GetDesc(&mut desc);
    let device = try make_device(&adapter);
    let luid = device.get().GetAdapterLuid();
    if (luid.LowPart != desc.AdapterLuid.LowPart || luid.HighPart != desc.AdapterLuid.HighPart) {
        return ok(1);
    }
    let heap = bound::D3D12_HEAP_PROPERTIES {
        Type: bound::D3D12_HEAP_TYPE.D3D12_HEAP_TYPE_DEFAULT,
        CPUPageProperty: bound::D3D12_CPU_PAGE_PROPERTY.D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
        MemoryPoolPreference: bound::D3D12_MEMORY_POOL.D3D12_MEMORY_POOL_UNKNOWN,
        CreationNodeMask: 0,
        VisibleNodeMask: 0,
    };
    let rd = bound::D3D12_RESOURCE_DESC {
        Dimension: bound::D3D12_RESOURCE_DIMENSION.D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        Alignment: 0,
        Width: 64,
        Height: 32,
        DepthOrArraySize: 1,
        MipLevels: 1,
        Format: bound::DXGI_FORMAT.DXGI_FORMAT_R8G8B8A8_UNORM,
        SampleDesc: bound::DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: bound::D3D12_TEXTURE_LAYOUT.D3D12_TEXTURE_LAYOUT_UNKNOWN,
        Flags: bound::D3D12_RESOURCE_FLAGS.D3D12_RESOURCE_FLAG_NONE,
    };
    let resource = try make_resource(&device, &heap, &rd);
    // 56 bytes, returned through the hidden RetVal pointer (member form).
    let back = resource.get().GetDesc();
    if (memory::size_of<bound::D3D12_RESOURCE_DESC>() != 56) {
        return ok(2);
    }
    if (back.Width != 64 || back.Height != 32 || back.MipLevels != 1 ||
        back.DepthOrArraySize != 1 || back.SampleDesc.Count != 1 ||
        back.Format != bound::DXGI_FORMAT.DXGI_FORMAT_R8G8B8A8_UNORM ||
        back.Dimension != bound::D3D12_RESOURCE_DIMENSION.D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        return ok(3);
    }
    return ok(0);
}

fn wic(): i32 fails com::HResult {
    let scope = try ole::initialize();
    // CLSID_WICImagingFactory = cacaf262-9370-4615-a13b-9f5539da4c0a.
    let clsid = com::Guid {
        data1: 0xcacaf262,
        data2: 0x9370,
        data3: 0x4615,
        data4: [0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a],
    };
    let factory = try ole::create_instance<bound::IWICImagingFactory>(&clsid);
    let stream = try factory.get().CreateStream();
    var bytes = png();
    // SAFETY: a sized buffer (`__RPC__in_ecount_full`): bytes outlives the stream's use of it.
    unsafe {
        try stream.get().InitializeFromMemory(&raw mut bytes[0], @N@);
    }
    let istream = try stream.cast<bound::IStream>();
    let decoder = try factory.get().CreateDecoderFromStream(
        istream.get(), null, bound::WICDecodeOptions.WICDecodeMetadataCacheOnDemand);
    var format = com::Guid { data1: 0, data2: 0, data3: 0, data4: [0, 0, 0, 0, 0, 0, 0, 0] };
    try decoder.get().GetContainerFormat(&mut format);
    // GUID_ContainerFormatPng = 1b7cfaf4-713f-473c-bbcd-6137425faeaf.
    let png = com::Guid {
        data1: 0x1b7cfaf4,
        data2: 0x713f,
        data3: 0x473c,
        data4: [0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf],
    };
    if (!format.equals(&png)) {
        return ok(11);
    }
    let frame = try decoder.get().GetFrame(0);
    var w: u32 = 0;
    var h: u32 = 0;
    try frame.get().GetSize(&mut w, &mut h);
    if (w != @W@ || h != @H@) {
        return ok(12);
    }
    return crux_stream(&factory);
}

// H9.3d (D-C398): a Crux IStream (bind-c --com-implement IStream) over the PNG bytes; WIC
// decodes from it. Callers are foreign: every pointer is checked, every count bounded.
struct PngStream impl bound::IStreamImpl {
    bytes: u8[@N@];
    pos: Atomic<u64>;
    reads: Atomic<u32>*;
}

/// Invariant: `reads` points at the test's counter, which outlives every stream reference
/// (checked: main's counter lives until its last Release).
PngStream impl unsafe Share;
/// Invariant: as Share.
PngStream impl unsafe Transfer;

const E_NOTIMPL: c_long = -2147467263; // 0x80004001
const STG_E_INVALIDFUNCTION: c_long = -2147287039; // 0x80030001
const STG_E_ACCESSDENIED: c_long = -2147287035; // 0x80030005
type BytePtr = u8*;

fn PngStream.Read(self: &PngStream, pv: void*?, cb: c_ulong, pcbRead: c_ulong*?): c_long {
    // SAFETY: the counter outlives the stream (type invariant).
    unsafe {
        discard (*self.reads).fetch_add_wrapping(1);
    }
    let at = self.pos.load();
    var n: u64 = 0;
    if (at < @N@) {
        n = @N@ - at;
    }
    if ((cb as u64) < n) {
        n = cb as u64;
    }
    if let out = pv {
        // SAFETY: IStream::Read's contract: pv holds cb bytes; n <= cb and at + n <= @N@.
        unsafe {
            memory::copy_nonoverlapping(&raw self.bytes[at as usize], memory::transmute<BytePtr>(out), n as usize);
        }
    } else {
        return STG_E_INVALIDFUNCTION;
    }
    self.pos.store(at + n);
    if let done = pcbRead {
        // SAFETY: an optional out count, written when given.
        unsafe {
            done.write(n as c_ulong);
        }
    }
    if (n < (cb as u64)) {
        return 1; // S_FALSE: the end
    }
    return 0;
}

fn PngStream.Write(self: &PngStream, pv: (const void*)?, cb: c_ulong, pcbWritten: c_ulong*?): c_long {
    return STG_E_ACCESSDENIED;
}

fn PngStream.Seek(self: &PngStream, dlibMove: bound::_LARGE_INTEGER, dwOrigin: c_ulong,
                  plibNewPosition: bound::_ULARGE_INTEGER*?): c_long {
    // SAFETY: every LARGE_INTEGER member is the same 8 bytes.
    var delta: i64 = 0;
    unsafe {
        delta = dlibMove.QuadPart;
    }
    var base: i64 = 0;
    if (dwOrigin == 1) {
        base = self.pos.load() as i64;
    } else if (dwOrigin == 2) {
        base = @N@;
    } else if (dwOrigin != 0) {
        return STG_E_INVALIDFUNCTION;
    }
    if (delta < -base || delta > @N@ - base) {
        return STG_E_INVALIDFUNCTION;
    }
    let at = (base + delta) as u64;
    self.pos.store(at);
    if let out = plibNewPosition {
        // SAFETY: an optional out position, written when given.
        unsafe {
            out.write(bound::_ULARGE_INTEGER { QuadPart: at });
        }
    }
    return 0;
}

fn PngStream.SetSize(self: &PngStream, libNewSize: bound::_ULARGE_INTEGER): c_long {
    return STG_E_ACCESSDENIED;
}

fn PngStream.CopyTo(self: &PngStream, pstm: bound::IStream*?, cb: bound::_ULARGE_INTEGER,
                    pcbRead: bound::_ULARGE_INTEGER*?, pcbWritten: bound::_ULARGE_INTEGER*?): c_long {
    return E_NOTIMPL;
}

fn PngStream.Commit(self: &PngStream, grfCommitFlags: c_ulong): c_long {
    return 0;
}

fn PngStream.Revert(self: &PngStream): c_long {
    return 0;
}

fn PngStream.LockRegion(self: &PngStream, libOffset: bound::_ULARGE_INTEGER, cb: bound::_ULARGE_INTEGER,
                        dwLockType: c_ulong): c_long {
    return E_NOTIMPL;
}

fn PngStream.UnlockRegion(self: &PngStream, libOffset: bound::_ULARGE_INTEGER, cb: bound::_ULARGE_INTEGER,
                          dwLockType: c_ulong): c_long {
    return E_NOTIMPL;
}

fn PngStream.Stat(self: &PngStream, pstatstg: bound::tagSTATSTG*?, grfStatFlag: c_ulong): c_long {
    if let out = pstatstg {
        let never = bound::_FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };
        let st = bound::tagSTATSTG {
            pwcsName: null, // STATFLAG_NONAME: no name to free
            type_: 2, // STGTY_STREAM
            cbSize: bound::_ULARGE_INTEGER { QuadPart: @N@ },
            mtime: never,
            ctime: never,
            atime: never,
            grfMode: 0,
            grfLocksSupported: 0,
            clsid: com::Guid { data1: 0, data2: 0, data3: 0, data4: [0, 0, 0, 0, 0, 0, 0, 0] },
            grfStateBits: 0,
            reserved: 0,
        };
        // SAFETY: the caller's STATSTG buffer holds one.
        unsafe {
            out.write(st);
        }
        return 0;
    }
    return STG_E_INVALIDFUNCTION;
}

fn PngStream.Clone(self: &PngStream, ppstm: bound::IStream**?): c_long {
    return E_NOTIMPL;
}

// A C view of any COM object's IUnknown slots, for the raw QueryInterface / count checks.
c struct RawVtbl {
    qi: extern C fn(Raw*, (const com::Guid*)?, void**?): i32;
    add_ref: extern C fn(Raw*): u32;
    release: extern C fn(Raw*): u32;
}
c struct Raw {
    vtbl: const RawVtbl*;
}
type RawPtr = Raw*;

fn crux_stream(factory: &Com<bound::IWICImagingFactory>): i32 fails com::HResult {
    var reads = Atomic<u32>.new(0);
    let istream = bound::IStream.implement(PngStream {
        bytes: png(),
        pos: Atomic<u64>.new(0),
        reads: &raw mut reads,
    });
    // N25: QueryInterface answers IUnknown, ISequentialStream (IStream's base) and IStream
    // with the one pointer, and nothing else (null out, E_NOINTERFACE).
    let seq = try istream.cast<bound::ISequentialStream>();
    let unknown = try istream.cast<com::IUnknown>();
    unsafe {
        if (memory::transmute<RawPtr>(seq.as_raw()) != memory::transmute<RawPtr>(istream.as_raw()) ||
            memory::transmute<RawPtr>(unknown.as_raw()) != memory::transmute<RawPtr>(istream.as_raw())) {
            return ok(21);
        }
        let u = memory::transmute<RawPtr>(istream.as_raw());
        var out: void*? = null;
        let other = bound::IWICStream.iid();
        if (((*(*u).vtbl).qi)(u, &raw other, com::void_slot(&mut out)) != com::E_NOINTERFACE || out != null) {
            return ok(22);
        }
        if (((*(*u).vtbl).qi)(u, &raw other, null) != com::E_POINTER) {
            return ok(23);
        }
        // istream + seq + unknown hold 3; AddRef / Release report the count.
        if (((*(*u).vtbl).add_ref)(u) != 4 || ((*(*u).vtbl).release)(u) != 3) {
            return ok(24);
        }
    }
    let decoder = try factory.get().CreateDecoderFromStream(
        istream.get(), null, bound::WICDecodeOptions.WICDecodeMetadataCacheOnDemand);
    let frame = try decoder.get().GetFrame(0);
    var w: u32 = 0;
    var h: u32 = 0;
    try frame.get().GetSize(&mut w, &mut h);
    if (w != @W@ || h != @H@) {
        return ok(25);
    }
    if (reads.load() == 0) {
        return ok(26); // WIC decoded through the Crux Read
    }
    return ok(0);
}

type UnknownPtr = bound::IUnknown*;

fn main(): i32 {
    match d3d12() {
        ok(v) => {
            if (v != 0) {
                return v;
            }
        },
        err(e) => {
            return 100;
        },
    }
    match wic() {
        ok(v) => {
            return v;
        },
        err(e) => {
            return 101;
        },
    }
}
"""

failures = []


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
        return True
    failures.append(name)
    print(f"FAIL {name}")
    if detail:
        print(detail[-4000:])
    return False


def main():
    crux, cruxc, work = (Path(a).resolve() for a in sys.argv[1:4])
    if os.name != "nt":
        print("SKIP bind-c-com-sdk: COM needs a Windows host")
        return 0
    bound_roots, system_roots = windows_roots()
    if not bound_roots:
        print("SKIP bind-c-com-sdk: no Windows SDK um/shared include directories")
        return 0
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    header = work / "com_sdk.h"
    header.write_text(HEADER, encoding="utf-8")
    com_root = work / "com_include"
    com_root.mkdir()
    for name in BOUND_HEADERS:
        source = next((r / name for r in bound_roots if (r / name).is_file()), None)
        if source is None:
            print(f"SKIP bind-c-com-sdk: the SDK has no {name}")
            return 0
        shutil.copyfile(source, com_root / name)
    args = ["--define", "UNICODE", "--include", str(com_root), "--system-include",
            str(clang_builtin_include()), "--overlay", str(HERE / "sdk" / "com-overlay.toml")]
    for root in bound_roots + system_roots:
        args += ["--system-include", str(root)]
    out = work / "bound.cx"
    ran = subprocess.run([str(crux), "bind-c", "--header", str(header), "--module", "bound",
                          "--target", "windows-x64", "--out", str(out), "--com",
                          "--com-implement", "IStream:ISequentialStream"] + args,
                         capture_output=True, text=True, timeout=600)
    if not expect("bind-c --com over d3d12.h + dxgi1_4.h + wincodec.h", ran.returncode == 0,
                  ran.stdout + ran.stderr):
        return finish()
    text = out.read_text(encoding="utf-8")
    for iface in ("ID3D12Device", "ID3D12Resource", "IDXGIFactory4", "IDXGIAdapter",
                  "IWICImagingFactory", "IWICBitmapDecoder", "IStream"):
        expect(f"{iface} impl unsafe com::Interface (sealed)",
               f"pub struct {iface} impl unsafe com::Interface {{" in text)
    # H9.3e: the MIDL `__RPC__out` / `__RPC__in_opt` slots WIC uses prove safe wrappers.
    for signature in ("pub fn IWICBitmapFrameDecode.GetSize(self: &IWICBitmapFrameDecode, "
                      "puiWidth: &mut c_uint, puiHeight: &mut c_uint)",
                      "pub fn IWICBitmapDecoder.GetContainerFormat(self: &IWICBitmapDecoder, "
                      "pguidContainerFormat: &mut com::Guid)",
                      "pub fn IDXGIAdapter.GetDesc(self: &IDXGIAdapter, pDesc: &mut "
                      "DXGI_ADAPTER_DESC)"):
        expect(f"safe: {signature[7:signature.index('(')]}", signature in text)
    # A NUL-terminated `[in] LPCWSTR` / `LPCSTR` is never a one-element borrow (D-C354).
    for signature in ("pub unsafe fn IWICImagingFactory.CreateDecoderFromFilename(",
                      "pub unsafe fn IWICStream.InitializeFromFilename("):
        expect(f"unsafe: {signature[11:-1]}", signature in text)
    # H9.3d (D-C398): only the asked interface gets a Crux implementation; its QueryInterface
    # answers IStream + its real base ISequentialStream, never an IUnknown-only marker.
    expect("IStreamImpl + IStream.implement", "\npub interface IStreamImpl {\n" in text and
           "\npub fn IStream.implement<T: IStreamImpl + Share + Transfer>(value: T): "
           "com::Com<IStream> {" in text)
    expect("QI iids = IStream + ISequentialStream",
           "let iids: com::Guid[2] = [IStream.iid(), ISequentialStream.iid()];" in text)
    expect("no other interface is implemented (opt-in)",
           text.count("\npub interface ") == text.count("\npub interface IStreamImpl {"))
    expect("no safe wrapper borrows a character: `&c_ushort` / `&c_char`",
           not any(line.startswith("pub fn ") and ("&c_ushort" in line or "&c_char" in line)
                   for line in text.splitlines()))
    # Verifier round (D-C358..D-C361): a MIDL-sized trailing `Y**`, a SAL pointer beside a count
    # and address-like descriptor handles / GPU addresses never prove a wrapper.
    for method in ("IWICBitmapEncoder.SetColorContexts", "IWICBitmapFrameEncode.SetColorContexts",
                   "ID3D12GraphicsCommandList.OMSetRenderTargets", "ID3D12Device.CreateSampler",
                   "ID3D12Device.CreateConstantBufferView", "ID3D12Device.CopyDescriptorsSimple"):
        expect(f"unsafe: {method}", f"\npub unsafe fn {method}(" in text and
               f"\npub fn {method}(" not in text)
    # D-C362: the aggregation outer unknown is kept without AddRef; never a safe borrow.
    for method in ("IClassFactory.CreateInstance", "ICallFactory.CreateCall",
                   "IPSFactoryBuffer.CreateProxy"):
        expect(f"unsafe: {method} (aggregation outer)",
               re.search(rf"\npub unsafe fn {re.escape(method)}[(<]", text) is not None and
               re.search(rf"\npub fn {re.escape(method)}[(<]", text) is None)
    outer_param = re.compile(r", \w*(?i:outer|ctrlunk|unkcontrol|controlling)\w*: \(?&")
    expect("no wrapper borrows an aggregation outer (`pUnkOuter: &X` / `(&X)?`)",
           not [line for line in text.splitlines()
                if line.startswith(("pub fn ", "pub unsafe fn ")) and outer_param.search(line)])
    # D-C363 (verifier 3, WARP debug layer msg 921): D3D12 command lists / queues keep interface
    # pointers WITHOUT AddRef, so a borrowed interface argument is unproved unless [[addref]]
    # vouches for the callee; these never are.
    for method in ("ID3D12GraphicsCommandList.EndQuery", "ID3D12GraphicsCommandList.BeginQuery",
                   "ID3D12GraphicsCommandList.SetPipelineState",
                   "ID3D12GraphicsCommandList.SetGraphicsRootSignature",
                   "ID3D12GraphicsCommandList.CopyResource",
                   "ID3D12GraphicsCommandList.CopyBufferRegion",
                   "ID3D12GraphicsCommandList.ExecuteBundle", "ID3D12GraphicsCommandList.Reset",
                   "ID3D12GraphicsCommandList.ClearState",
                   "ID3D12GraphicsCommandList4.SetPipelineState1",
                   "ID3D12GraphicsCommandList10.CopyResource", "ID3D12Device.CreateCommandList",
                   "ID3D12CommandQueue.CopyTileMappings"):
        expect(f"unsafe: {method} (retention)",
               re.search(rf"\npub unsafe fn {re.escape(method)}[(<]", text) is not None and
               re.search(rf"\npub fn {re.escape(method)}[(<]", text) is None)
    expect("no D3D12 command list / queue method borrows an interface in safe code",
           not [line for line in text.splitlines()
                if re.match(r"pub fn ID3D12(GraphicsCommandList\d*|CommandQueue)\.", line) and
                re.search(r", \w+: \(?&ID3D12", line)])
    # [[addref]]-vouched (sdk/com-overlay.toml): the callee AddRefs what it keeps.
    for method in ("IWICImagingFactory.CreateDecoderFromStream", "IWICBitmapDecoder.Initialize",
                   "IWICBitmapEncoder.Initialize"):
        expect(f"safe: {method} ([[addref]])",
               re.search(rf"\npub fn {re.escape(method)}[(<]", text) is not None)
    expect("every [[addref]] entry vouches for a bound method", "[[addref]]" not in text and
           "addref entry" not in text, "\n".join(line for line in text.splitlines()
                                                 if "addref" in line.lower())[:4000])
    # A parameter (`, name: T`), not a result (`): T`): returning an address reads nothing.
    address_param = re.compile(r", \w+: [^,):]*(DESCRIPTOR_HANDLE|GPU_VIRTUAL_ADDRESS)")
    expect("no safe wrapper takes an address-like D3D12 value",
           not [line for line in text.splitlines()
                if line.startswith("pub fn ") and address_param.search(line)])
    safe_count = sum(1 for line in text.splitlines()
                     if line.startswith("pub fn ") and "(self: &" in line)
    unsafe_count = sum(1 for line in text.splitlines()
                       if line.startswith("pub unsafe fn ") and "(self: &" in line)
    print(f"info safe COM wrappers: {safe_count}, unsafe: {unsafe_count}")
    png = png_bytes()
    main_cx = (MAIN.replace("@N@", str(len(png))).replace("@BYTES@", ", ".join(map(str, png)))
               .replace("@W@", str(PNG_W)).replace("@H@", str(PNG_H)))
    (work / "main.cx").write_text(main_cx, encoding="utf-8")
    libs = ["--link-lib=d3d12", "--link-lib=dxgi", "--link-lib=ole32"]
    for level, flags in (("O0", []), ("O2", ["--release"])):
        exe = work / f"com-sdk-{level}.exe"
        built = subprocess.run([str(cruxc), "build", str(work / "main.cx"), "-o", str(exe),
                                "--cache-root", str(work / f"cache-{level}")] + libs + flags,
                               capture_output=True, text=True, timeout=900, cwd=work)
        if not expect(f"{level} builds against the SDK binding", built.returncode == 0,
                      built.stdout + built.stderr):
            continue
        result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
        expect(f"{level} D3D12 WARP + WIC PNG through the wrappers (exit = failing check)",
               result.returncode == 0, f"exit {result.returncode}\n{result.stdout}{result.stderr}")
    return finish()


def finish():
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all bind-c --com SDK checks pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
