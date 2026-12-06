#!/usr/bin/env python3
"""Sampling profiler (leaf + call stacks) for a running Windows process; no admin, no installs.

`wpr` / `xperf` need an elevated shell (http-perf.md section 12, S1 gap). This samples instead:
every `1 / --hz` seconds it suspends each thread of `--pid`, reads its registers
(GetThreadContext) and copies the top of its stack, then resumes it. Stacks are unwound afterwards
with dbghelp `StackWalk64` (x64 unwind data of the live process; stack bytes from the copy).
Frames resolve to `module!function`: the main exe via `llvm-symbolizer` + its PDB, other modules
via their export tables (syscall stubs show as `ntdll!NtXxx` / `ZwXxx`, i.e. kernel time).
Samples whose leaf is a wait (`ZwWaitFor*`, `ZwRemoveIoCompletion*`, ...) count as idle.

Usage:
  python scripts/win_sample_profile.py --pid N [--seconds 10] [--hz 500] [--exe PATH]
         [--symbolizer PATH] [--top 40] [--depth 24] [--out report.txt]

Report: per busy thread, top self (leaf) functions, top inclusive functions, and the callers of
the top leaves; then the same over all threads, and module shares.
"""
from __future__ import annotations

import argparse
import bisect
import collections
import ctypes
import ctypes.wintypes as wt
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)
dbghelp = ctypes.WinDLL("dbghelp", use_last_error=True)

TH32CS_SNAPTHREAD = 0x4
THREAD_ACCESS = 0x0002 | 0x0008 | 0x0040  # SUSPEND_RESUME | GET_CONTEXT | QUERY_INFORMATION
PROCESS_ACCESS = 0x0400 | 0x0010  # QUERY_INFORMATION | VM_READ
CONTEXT_FULL = 0x0010000B
CTX_SIZE = 1232
LIST_MODULES_ALL = 0x03
STACK_COPY = 16384
WAIT_LEAVES = (
    "ZwWaitForAlertByThreadId", "ZwWaitForSingleObject", "ZwWaitForMultipleObjects",
    "ZwRemoveIoCompletionEx", "ZwRemoveIoCompletion", "ZwDelayExecution",
    "ZwWaitForWorkViaWorkerFactory", "NtWaitForAlertByThreadId", "NtWaitForSingleObject",
    "NtWaitForMultipleObjects", "NtRemoveIoCompletionEx", "NtDelayExecution",
    "ZwUserMsgWaitForMultipleObjectsEx", "NtWaitForWorkViaWorkerFactory",
)


class THREADENTRY32(ctypes.Structure):
    _fields_ = [
        ("dwSize", wt.DWORD), ("cntUsage", wt.DWORD), ("th32ThreadID", wt.DWORD),
        ("th32OwnerProcessID", wt.DWORD), ("tpBasePri", ctypes.c_long),
        ("tpDeltaPri", ctypes.c_long), ("dwFlags", wt.DWORD),
    ]


class MODULEINFO(ctypes.Structure):
    _fields_ = [("lpBaseOfDll", ctypes.c_void_p), ("SizeOfImage", wt.DWORD), ("EntryPoint", ctypes.c_void_p)]


k32.CreateToolhelp32Snapshot.restype = wt.HANDLE
k32.OpenThread.restype = wt.HANDLE
k32.OpenProcess.restype = wt.HANDLE
k32.SuspendThread.argtypes = [wt.HANDLE]
k32.ResumeThread.argtypes = [wt.HANDLE]
k32.GetThreadContext.argtypes = [wt.HANDLE, ctypes.c_void_p]
k32.GetThreadTimes.argtypes = [wt.HANDLE] + [ctypes.POINTER(ctypes.c_ulonglong)] * 4
k32.CloseHandle.argtypes = [wt.HANDLE]
k32.ReadProcessMemory.argtypes = [wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]

READ_MEM = ctypes.WINFUNCTYPE(wt.BOOL, wt.HANDLE, ctypes.c_uint64, ctypes.c_void_p, wt.DWORD, ctypes.POINTER(wt.DWORD))
dbghelp.SymInitializeW.argtypes = [wt.HANDLE, ctypes.c_wchar_p, wt.BOOL]
dbghelp.SymSetOptions.argtypes = [wt.DWORD]
dbghelp.SymCleanup.argtypes = [wt.HANDLE]
dbghelp.StackWalk64.argtypes = [wt.DWORD, wt.HANDLE, wt.HANDLE, ctypes.c_void_p, ctypes.c_void_p, READ_MEM,
                                ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
FN_TABLE = ctypes.cast(dbghelp.SymFunctionTableAccess64, ctypes.c_void_p)
MOD_BASE = ctypes.cast(dbghelp.SymGetModuleBase64, ctypes.c_void_p)


def list_threads(pid: int) -> list[int]:
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    te = THREADENTRY32()
    te.dwSize = ctypes.sizeof(te)
    out = []
    ok = k32.Thread32First(snap, ctypes.byref(te))
    while ok:
        if te.th32OwnerProcessID == pid:
            out.append(te.th32ThreadID)
        ok = k32.Thread32Next(snap, ctypes.byref(te))
    k32.CloseHandle(snap)
    return out


def list_modules(hp) -> list[tuple[int, int, str]]:
    mods = (ctypes.c_void_p * 1024)()
    needed = wt.DWORD()
    psapi.EnumProcessModulesEx(hp, mods, ctypes.sizeof(mods), ctypes.byref(needed), LIST_MODULES_ALL)
    n = min(needed.value // ctypes.sizeof(ctypes.c_void_p), 1024)
    out = []
    for i in range(n):
        mi = MODULEINFO()
        psapi.GetModuleInformation(hp, ctypes.c_void_p(mods[i]), ctypes.byref(mi), ctypes.sizeof(mi))
        name = ctypes.create_unicode_buffer(520)
        psapi.GetModuleFileNameExW(hp, ctypes.c_void_p(mods[i]), name, 520)
        out.append((mi.lpBaseOfDll or 0, mi.SizeOfImage, name.value))
    return sorted(out)


def pe_info(path: str) -> tuple[int, list[tuple[int, str]]]:
    """(preferred ImageBase, sorted [(rva, export name)])."""
    try:
        data = Path(path).read_bytes()
    except OSError:
        return 0, []
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    opt = pe + 24
    if struct.unpack_from("<H", data, opt)[0] != 0x20B:
        return 0, []
    image_base = struct.unpack_from("<Q", data, opt + 24)[0]
    exp_rva, exp_size = struct.unpack_from("<II", data, opt + 112)
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    sec_off = opt + struct.unpack_from("<H", data, pe + 20)[0]
    secs = []
    for i in range(nsec):
        vsize, va, raw_size, raw_ptr = struct.unpack_from("<IIII", data, sec_off + i * 40 + 8)
        secs.append((va, max(vsize, raw_size), raw_ptr))

    def off(rva: int) -> int | None:
        for va, sz, ptr in secs:
            if va <= rva < va + sz:
                return rva - va + ptr
        return None

    exports: list[tuple[int, str]] = []
    e = off(exp_rva) if exp_rva else None
    if e is not None:
        nnames, funcs, names, ords = struct.unpack_from("<IIII", data, e + 24)
        fo, no, oo = off(funcs), off(names), off(ords)
        if fo is not None and no is not None and oo is not None:
            for i in range(nnames):
                nrva = struct.unpack_from("<I", data, no + i * 4)[0]
                ordinal = struct.unpack_from("<H", data, oo + i * 2)[0]
                frva = struct.unpack_from("<I", data, fo + ordinal * 4)[0]
                if exp_rva <= frva < exp_rva + exp_size:
                    continue  # forwarder
                so = off(nrva)
                if so is None:
                    continue
                end = data.index(b"\0", so)
                exports.append((frva, data[so:end].decode("ascii", "replace")))
    exports.sort()
    return image_base, exports


def sample(hp, pid: int, seconds: float, hz: float):
    handles = {}
    for t in list_threads(pid):
        h = k32.OpenThread(THREAD_ACCESS, False, t)
        if h:
            handles[t] = h
    raw = ctypes.create_string_buffer(CTX_SIZE + 16)
    ctx_addr = (ctypes.addressof(raw) + 15) & ~15
    stack_buf = ctypes.create_string_buffer(STACK_COPY)
    got_n = ctypes.c_size_t()
    samples = collections.defaultdict(list)  # tid -> [(ctx bytes, rsp, stack bytes)]
    c, e, kt, ut = (ctypes.c_ulonglong() for _ in range(4))
    cpu0 = {}
    for t, h in handles.items():
        k32.GetThreadTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(kt), ctypes.byref(ut))
        cpu0[t] = kt.value + ut.value
    period = 1.0 / hz
    end = time.perf_counter() + seconds
    nxt = time.perf_counter()
    rounds = 0
    flags = struct.pack("<I", CONTEXT_FULL)
    while time.perf_counter() < end:
        for t, h in handles.items():
            if k32.SuspendThread(h) == 0xFFFFFFFF:
                continue
            ctypes.memmove(ctx_addr + 0x30, flags, 4)
            got = k32.GetThreadContext(h, ctypes.c_void_p(ctx_addr))
            stack = b""
            if got:
                rsp = ctypes.c_uint64.from_address(ctx_addr + 0x98).value
                size = STACK_COPY
                while size >= 512:
                    if k32.ReadProcessMemory(hp, ctypes.c_void_p(rsp), stack_buf, size, ctypes.byref(got_n)):
                        stack = stack_buf.raw[:got_n.value]
                        break
                    size //= 2  # crossed the stack top: retry smaller
            k32.ResumeThread(h)
            if got:
                samples[t].append((ctypes.string_at(ctx_addr, CTX_SIZE), rsp, stack))
        rounds += 1
        nxt += period
        delay = nxt - time.perf_counter()
        if delay > 0:
            time.sleep(delay)
        else:
            nxt = time.perf_counter()
    cpu = {}
    for t, h in handles.items():
        k32.GetThreadTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(kt), ctypes.byref(ut))
        cpu[t] = (kt.value + ut.value - cpu0[t]) / 1e7
        k32.CloseHandle(h)
    return samples, cpu, rounds


class Walker:
    def __init__(self, hp, depth: int):
        self.hp = hp
        self.depth = depth
        self.stack = b""
        self.rsp = 0
        self.cb = READ_MEM(self._read)
        dbghelp.SymSetOptions(0x4 | 0x2)  # DEFERRED_LOADS | UNDNAME
        dbghelp.SymInitializeW(hp, None, True)
        self.ctx_raw = ctypes.create_string_buffer(CTX_SIZE + 16)
        self.ctx_addr = (ctypes.addressof(self.ctx_raw) + 15) & ~15
        self.frame = ctypes.create_string_buffer(1024)

    def _read(self, _hp, addr, buf, size, nread):
        off = addr - self.rsp
        if 0 <= off and off + size <= len(self.stack):
            ctypes.memmove(buf, self.stack[off:off + size], size)
            if nread:
                nread[0] = size
            return True
        n = ctypes.c_size_t()
        ok = k32.ReadProcessMemory(self.hp, ctypes.c_void_p(addr), buf, size, ctypes.byref(n))
        if nread:
            nread[0] = n.value
        return bool(ok)

    def walk(self, ctx: bytes, rsp: int, stack: bytes) -> list[int]:
        self.stack, self.rsp = stack, rsp
        ctypes.memmove(self.ctx_addr, ctx, CTX_SIZE)
        rip = ctypes.c_uint64.from_address(self.ctx_addr + 0xF8).value
        rbp = ctypes.c_uint64.from_address(self.ctx_addr + 0xA0).value
        ctypes.memset(self.frame, 0, 1024)
        fa = ctypes.addressof(self.frame)
        for off, val in ((0, rip), (32, rbp), (48, rsp)):
            ctypes.c_uint64.from_address(fa + off).value = val
            ctypes.c_uint32.from_address(fa + off + 12).value = 3  # AddrModeFlat
        pcs = []
        while len(pcs) < self.depth:
            if not dbghelp.StackWalk64(0x8664, self.hp, None, fa, ctypes.c_void_p(self.ctx_addr), self.cb,
                                       FN_TABLE, MOD_BASE, None):
                break
            pc = ctypes.c_uint64.from_address(fa).value
            if pc == 0:
                break
            pcs.append(pc if not pcs else pc - 1)  # return address -> inside the call
        return pcs or [rip]


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pid", type=int, required=True)
    ap.add_argument("--seconds", type=float, default=10.0)
    ap.add_argument("--hz", type=float, default=500.0)
    ap.add_argument("--exe", help="main exe (with PDB beside it) for llvm-symbolizer")
    ap.add_argument("--symbolizer", default=shutil.which("llvm-symbolizer") or r"C:\Program Files\LLVM\bin\llvm-symbolizer.exe")
    ap.add_argument("--top", type=int, default=40)
    ap.add_argument("--depth", type=int, default=24)
    ap.add_argument("--out", type=Path)
    args = ap.parse_args()

    hp = k32.OpenProcess(PROCESS_ACCESS, False, args.pid)
    if not hp:
        raise SystemExit(f"OpenProcess({args.pid}) failed")
    raw_samples, cpu_used, rounds = sample(hp, args.pid, args.seconds, args.hz)
    mods = list_modules(hp)
    starts = [m[0] for m in mods]
    exe_path = os.path.normcase(os.path.abspath(args.exe)) if args.exe else None
    pe_cache: dict[str, tuple[int, list]] = {}
    names: dict[int, str] = {}
    exe_queries: dict[int, int] = {}

    def resolve(r: int) -> None:
        if r in names or r in exe_queries:
            return
        i = bisect.bisect_right(starts, r) - 1
        if i < 0 or r >= mods[i][0] + mods[i][1]:
            names[r] = "?"
            return
        mbase, _, mpath = mods[i]
        if mpath not in pe_cache:
            pe_cache[mpath] = pe_info(mpath)
        if exe_path and os.path.normcase(mpath) == exe_path:
            exe_queries[r] = r - mbase + pe_cache[mpath][0]
            return
        exps = pe_cache[mpath][1]
        rva = r - mbase
        j = bisect.bisect_right(exps, (rva, "\uffff")) - 1
        names[r] = f"{os.path.basename(mpath)}!{exps[j][1]}" if j >= 0 else f"{os.path.basename(mpath)}!+{rva:#x}"

    # Leaf names first (cheap) to skip walking idle samples.
    for lst in raw_samples.values():
        for ctx, _, _ in lst:
            resolve(ctypes.c_uint64.from_buffer_copy(ctx, 0xF8).value)

    def flush_exe() -> None:
        if not exe_queries:
            return
        items = list(exe_queries.items())
        uniq = sorted({a for _, a in items})
        inp = "\n".join(f"{a:#x}" for a in uniq) + "\n"
        p = subprocess.run([args.symbolizer, f"--obj={args.exe}", "--functions=linkage", "--no-inlines",
                            "--output-style=GNU"], input=inp, capture_output=True, text=True)
        lines = p.stdout.splitlines()
        res = {a: (lines[2 * i] if 2 * i < len(lines) else "?") for i, a in enumerate(uniq)}
        ename = os.path.basename(args.exe)
        for r, a in items:
            names[r] = f"{ename}!{res.get(a, '?')}"
        exe_queries.clear()

    flush_exe()

    def is_wait(n: str) -> bool:
        return n.split("!", 1)[-1] in WAIT_LEAVES

    walker = Walker(hp, args.depth)
    stacks: dict[int, list[list[int]]] = collections.defaultdict(list)
    idle: collections.Counter = collections.Counter()
    for t, lst in raw_samples.items():
        for ctx, rsp, stack in lst:
            leaf = ctypes.c_uint64.from_buffer_copy(ctx, 0xF8).value
            if is_wait(names.get(leaf, "?")):
                idle[t] += 1
                continue
            pcs = walker.walk(ctx, rsp, stack)
            for pc in pcs:
                resolve(pc)
            stacks[t].append(pcs)
    flush_exe()
    dbghelp.SymCleanup(hp)
    k32.CloseHandle(hp)

    out: list[str] = []
    total_cpu = sum(cpu_used.values())
    out.append(f"rounds={rounds} threads={len(raw_samples)} process CPU in window={total_cpu:.2f}s "
               f"({args.seconds:.1f}s sampled)")
    all_self: collections.Counter = collections.Counter()
    all_incl: collections.Counter = collections.Counter()
    all_callers: dict[str, collections.Counter] = collections.defaultdict(collections.Counter)
    mod_count: collections.Counter = collections.Counter()

    def report(title: str, n_busy: int, self_c, incl_c, callers) -> None:
        out.append(title)
        out.append("  -- self")
        for fn, n in self_c.most_common(args.top):
            out.append(f"  {100.0 * n / n_busy:5.1f}%  {n:6d}  {fn}")
        out.append("  -- inclusive")
        for fn, n in incl_c.most_common(args.top):
            out.append(f"  {100.0 * n / n_busy:5.1f}%  {n:6d}  {fn}")
        out.append("  -- callers of top self frames")
        for fn, _ in self_c.most_common(8):
            cs = callers.get(fn)
            if not cs:
                continue
            top = ", ".join(f"{c} {100.0 * k / n_busy:.1f}%" for c, k in cs.most_common(4))
            out.append(f"  {fn} <- {top}")

    for t in sorted(raw_samples, key=lambda k: -cpu_used.get(k, 0)):
        busy = stacks.get(t, [])
        if not busy:
            continue
        self_c: collections.Counter = collections.Counter()
        incl_c: collections.Counter = collections.Counter()
        callers: dict[str, collections.Counter] = collections.defaultdict(collections.Counter)
        for pcs in busy:
            fr = [names.get(pc, "?") for pc in pcs]
            self_c[fr[0]] += 1
            for fn in set(fr):
                incl_c[fn] += 1
            # first caller frame that is a different function (skips self-recursion / thunks)
            for c in fr[1:]:
                if c != fr[0]:
                    callers[fr[0]][c] += 1
                    break
            mod_count[fr[0].split("!", 1)[0]] += 1
        all_self.update(self_c)
        all_incl.update(incl_c)
        for k, v in callers.items():
            all_callers[k].update(v)
        report(f"\n== thread {t}: CPU {cpu_used.get(t, 0):.2f}s, busy samples {len(busy)}, idle {idle[t]}",
               len(busy), self_c, incl_c, callers)
    tot = sum(all_self.values()) or 1
    report(f"\n== all threads (busy samples {tot})", tot, all_self, all_incl, all_callers)
    out.append("\n== modules (self)")
    for m, n in mod_count.most_common(20):
        out.append(f"  {100.0 * n / tot:5.1f}%  {n:6d}  {m}")
    text = "\n".join(out) + "\n"
    if args.out:
        args.out.write_text(text, encoding="utf-8")
    sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
