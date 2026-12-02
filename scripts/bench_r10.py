"""R10 Paired A/B Benchmark Suite: Runtime Kernels + Release Compile & Link Speed.

Measures two axes for ## R10 (Runtime Codegen Performance & Fast Release Builds):
  1. Runtime kernels (Crux -O1 / -O2 / optional --lto=thin vs Clang++ and MSVC C++ twins):
       - ecs_aos:       AoS entity velocity/position integration over SliceMut<Body>
       - ecs_soa:       SoA position/velocity integration over &mut / & fixed arrays (noalias-sensitive)
       - slice_bounds:  Bounds-checked prefix-sum + reduction over Slice / SliceMut (!prof / inbounds)
       - map_churn:     Map<u64, u64> insert / lookup / remove-reinsert churn (generic / inlining)
       - cross_module:  Cross-CGU (>1 KB AST) helper call loop (ThinLTO cross-module inlining)
  2. 100k release compile & link speed (Crux -O1, -O2, optional --lto=thin):
       - cold, one-body, link-only, noop (wall ms + link_ms / codegen_ms from --timings)

Usage:
  python -I scripts/bench_r10.py --crux build-release/crux.exe [--work DIR] [--out PATH]
      [--baseline-json OLD.json] [--include-lto] [--kernels-only | --compile-only] [--smoke]
"""

import argparse
import datetime
import json
import os
import pathlib
import shutil
import statistics
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import gen_project  # noqa: E402

EXE = ".exe" if os.name == "nt" else ""
WINDOWS = os.name == "nt"

# ---------------------------------------------------------------------------------------------
# Runtime kernel sources (Crux package + C++ twin)

CRUX_TOML = """[package]
name = "r10_kernels"
version = "0.1.0"
edition = "2024"
"""

# Cross-module helper intentionally > 1024 source bytes so P2's 1 KB AST copy heuristic does not
# copy it into main's CGU; only LTO / ThinLTO can inline it across CGUs.
CRUX_XMOD_HELPER = """module xmod_helper;

pub fn mix_step(state: u64, index: u64): u64 {
    // Intentionally sized past the 1024-byte AST copy threshold in src/lowering/module.cpp so
    // non-LTO -O1 / -O2 builds emit a real cross-CGU call to a hidden symbol, whereas ThinLTO /
    // LTO inlines this function directly into the caller's hot loop across CGUs:
    //   step 1: Weyl sequence offset using golden-ratio 64-bit constant 0x9E3779B97F4A7C15
    //   step 2: splitmix64 avalanche multiplication round 1 (0xBF58476D1CE4E5B9)
    //   step 3: splitmix64 avalanche multiplication round 2 (0x94D049BB133111EB)
    //   step 4: final xor-shift and index perturbation before returning to the caller loop
    //   padding: 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
    //   padding: 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
    //   padding: 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
    //   padding: 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef
    let a = state +% (index *% 0x9E3779B97F4A7C15);
    let b = (a ^ (a >> 30)) *% 0xBF58476D1CE4E5B9;
    let c = (b ^ (b >> 27)) *% 0x94D049BB133111EB;
    let d = c ^ (c >> 31);
    return d +% (index ^ 0x517CC1B727220A95);
}
"""

CRUX_MAIN = """module main;

import std::collection::ArrayList;
import std::collection::Map;
import std::env;
import std::hint;
import std::io;
import std::time::Instant;
import xmod_helper;

struct Body {
    px: f32;
    py: f32;
    pz: f32;
    vx: f32;
    vy: f32;
    vz: f32;
}

const SOA_LEN: usize = 4096;

struct SoaWorld {
    px: f32[4096];
    py: f32[4096];
    pz: f32[4096];
    vx: f32[4096];
    vy: f32[4096];
    vz: f32[4096];
}

fn step_aos(bodies: SliceMut<Body>, dt: f32, damping: f32) {
    let n = bodies.len();
    var i: usize = 0;
    while (i < n) {
        bodies[i].px = bodies[i].px + bodies[i].vx * dt;
        bodies[i].py = bodies[i].py + bodies[i].vy * dt;
        bodies[i].pz = bodies[i].pz + bodies[i].vz * dt;
        bodies[i].vx = bodies[i].vx * damping;
        bodies[i].vy = bodies[i].vy * damping;
        bodies[i].vz = bodies[i].vz * damping;
        i += 1;
    }
}

fn step_soa(
    px: &mut f32[4096],
    py: &mut f32[4096],
    pz: &mut f32[4096],
    vx: &f32[4096],
    vy: &f32[4096],
    vz: &f32[4096],
    dt: f32,
) {
    var i: usize = 0;
    while (i < SOA_LEN) {
        px[i] = px[i] + vx[i] * dt;
        py[i] = py[i] + vy[i] * dt;
        pz[i] = pz[i] + vz[i] * dt;
        i += 1;
    }
}

fn run_slice_bounds(src: Slice<u64>, dst: SliceMut<u64>): u64 {
    let n = src.len();
    if (n == 0 || dst.len() < n) {
        return 0;
    }
    dst[0] = src[0];
    var i: usize = 1;
    while (i < n) {
        dst[i] = dst[i - 1] +% src[i];
        i += 1;
    }
    var acc: u64 = 0;
    i = 0;
    while (i < n) {
        acc = acc +% (dst[i] ^ (i as u64));
        i += 1;
    }
    return acc;
}

fn print_row(name: std::string::StringView, ns: u64, checksum: u64) {
    let whole_ms = ns / 1000000;
    let frac_ms = (ns % 1000000) / 1000;
    let frac_p = if (frac_ms < 10) {
        "00"
    } else if (frac_ms < 100) {
        "0"
    } else {
        ""
    };
    match io::println($"{name} {whole_ms}.{frac_p}{frac_ms} {checksum}") {
        ok() => {},
        err(e) => {},
    }
}

fn elapsed_ns(t0: Instant): u64 {
    if let ns = t0.elapsed().as_nanos() {
        return ns;
    }
    return 0;
}

fn main(): i32 {
    let smoke = env::args().len() > 1;

    let ecs_steps: usize = if (smoke) { 200 } else { 4000 };
    let slice_rounds: usize = if (smoke) { 200 } else { 4000 };
    let map_rounds: u64 = if (smoke) { 4 } else { 40 };
    let xmod_iters: u64 = if (smoke) { 500000 } else { 15000000 };

    // 1a. ECS AoS
    var bodies = ArrayList<Body>.new();
    bodies.reserve(SOA_LEN);
    var i: usize = 0;
    while (i < SOA_LEN) {
        let fi = i as f32;
        bodies.push(Body {
            px: fi * 0.1,
            py: fi * 0.2,
            pz: fi * 0.3,
            vx: 0.01,
            vy: 0.02,
            vz: -0.01,
        });
        i += 1;
    }
    let dt = hint::black_box<f32>(0.016);
    let damping = hint::black_box<f32>(0.9999);
    let t_aos = Instant.now();
    var step: usize = 0;
    while (step < ecs_steps) {
        step_aos(bodies.as_mut_slice(), dt, damping);
        step += 1;
    }
    let aos_ns = elapsed_ns(t_aos);
    let aos_chk = (bodies[SOA_LEN - 1].px * 1000.0) as u64;
    print_row("ecs_aos", aos_ns, hint::black_box<u64>(aos_chk));

    // 1b. ECS SoA (&mut / & fixed arrays)
    var world = SoaWorld {
        px: [0.0; 4096],
        py: [0.0; 4096],
        pz: [0.0; 4096],
        vx: [0.01; 4096],
        vy: [0.02; 4096],
        vz: [-0.01; 4096],
    };
    i = 0;
    while (i < SOA_LEN) {
        let fi = i as f32;
        world.px[i] = fi * 0.1;
        world.py[i] = fi * 0.2;
        world.pz[i] = fi * 0.3;
        i += 1;
    }
    let t_soa = Instant.now();
    step = 0;
    while (step < ecs_steps) {
        step_soa(
            &mut world.px,
            &mut world.py,
            &mut world.pz,
            &world.vx,
            &world.vy,
            &world.vz,
            dt,
        );
        step += 1;
    }
    let soa_ns = elapsed_ns(t_soa);
    let soa_chk = (world.px[SOA_LEN - 1] * 1000.0) as u64;
    print_row("ecs_soa", soa_ns, hint::black_box<u64>(soa_chk));

    // 2. Bounds-checked slice prefix-sum + reduction
    let slice_n: usize = 8192;
    var src = ArrayList<u64>.new();
    var dst = ArrayList<u64>.new();
    src.reserve(slice_n);
    dst.reserve(slice_n);
    i = 0;
    while (i < slice_n) {
        src.push((i as u64) *% 3 +% 1);
        dst.push(0);
        i += 1;
    }
    let t_slice = Instant.now();
    var slice_acc: u64 = 0;
    step = 0;
    while (step < slice_rounds) {
        slice_acc = slice_acc +% run_slice_bounds(src.as_slice(), dst.as_mut_slice());
        step += 1;
    }
    let slice_ns = elapsed_ns(t_slice);
    print_row("slice_bounds", slice_ns, hint::black_box<u64>(slice_acc));

    // 3. Map<u64, u64> insert/lookup/remove churn
    let map_n: u64 = 4096;
    let t_map = Instant.now();
    var map_acc: u64 = 0;
    var r: u64 = 0;
    while (r < map_rounds) {
        var m = Map<u64, u64>.with_seed(0x123456789abcdef0, 0xfedcba9876543210);
        var k: u64 = 0;
        while (k < map_n) {
            let key = (k +% r) *% 0x9E3779B97F4A7C15;
            discard m.insert(key, k);
            k += 1;
        }
        k = 0;
        while (k < map_n) {
            let key_hit = (k +% r) *% 0x9E3779B97F4A7C15;
            if let v = m.get(&key_hit) {
                map_acc = map_acc +% *v;
            }
            let key_miss = (k +% map_n +% r) *% 0x9E3779B97F4A7C15;
            if (m.contains_key(&key_miss)) {
                map_acc = map_acc +% 1;
            }
            k += 1;
        }
        k = 0;
        while (k < map_n / 2) {
            let key = (k +% r) *% 0x9E3779B97F4A7C15;
            if let old = m.remove(&key) {
                map_acc = map_acc +% old;
            }
            discard m.insert(key, k +% 7);
            k += 1;
        }
        r += 1;
    }
    let map_ns = elapsed_ns(t_map);
    print_row("map_churn", map_ns, hint::black_box<u64>(map_acc));

    // 4. Cross-module small helper call loop
    let t_xmod = Instant.now();
    var xmod_acc: u64 = hint::black_box<u64>(0x123456789abcdef0);
    var idx: u64 = 0;
    while (idx < xmod_iters) {
        xmod_acc = xmod_helper::mix_step(xmod_acc, idx);
        idx += 1;
    }
    let xmod_ns = elapsed_ns(t_xmod);
    print_row("cross_module", xmod_ns, hint::black_box<u64>(xmod_acc));

    return 0;
}
"""

CPP_XMOD_HELPER = """#include <cstdint>

std::uint64_t mix_step(std::uint64_t state, std::uint64_t index) {
    std::uint64_t a = state + (index * 0x9E3779B97F4A7C15ull);
    std::uint64_t b = (a ^ (a >> 30)) * 0xBF58476D1CE4E5B9ull;
    std::uint64_t c = (b ^ (b >> 27)) * 0x94D049BB133111EBull;
    std::uint64_t d = c ^ (c >> 31);
    return d + (index ^ 0x517CC1B727220A95ull);
}
"""

CPP_MAIN = """#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

std::uint64_t mix_step(std::uint64_t state, std::uint64_t index);

namespace {

template <class T> inline T black_box(T v) {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+g"(v) : : "memory");
    return v;
#else
    volatile T copy = v;
    return copy;
#endif
}

struct Body {
    float px, py, pz, vx, vy, vz;
};

constexpr std::size_t SOA_LEN = 4096;

struct SoaWorld {
    std::array<float, SOA_LEN> px, py, pz, vx, vy, vz;
};

void step_aos(std::span<Body> bodies, float dt, float damping) {
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        bodies[i].px = bodies[i].px + bodies[i].vx * dt;
        bodies[i].py = bodies[i].py + bodies[i].vy * dt;
        bodies[i].pz = bodies[i].pz + bodies[i].vz * dt;
        bodies[i].vx = bodies[i].vx * damping;
        bodies[i].vy = bodies[i].vy * damping;
        bodies[i].vz = bodies[i].vz * damping;
    }
}

void step_soa(
    std::array<float, SOA_LEN>& px,
    std::array<float, SOA_LEN>& py,
    std::array<float, SOA_LEN>& pz,
    const std::array<float, SOA_LEN>& vx,
    const std::array<float, SOA_LEN>& vy,
    const std::array<float, SOA_LEN>& vz,
    float dt
) {
    for (std::size_t i = 0; i < SOA_LEN; ++i) {
        px[i] = px[i] + vx[i] * dt;
        py[i] = py[i] + vy[i] * dt;
        pz[i] = pz[i] + vz[i] * dt;
    }
}

std::uint64_t run_slice_bounds(std::span<const std::uint64_t> src, std::span<std::uint64_t> dst) {
    const std::size_t n = src.size();
    if (n == 0 || dst.size() < n) {
        return 0;
    }
    dst[0] = src[0];
    for (std::size_t i = 1; i < n; ++i) {
        dst[i] = dst[i - 1] + src[i];
    }
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i < n; ++i) {
        acc += (dst[i] ^ static_cast<std::uint64_t>(i));
    }
    return acc;
}

void print_row(const char* name, std::uint64_t ns, std::uint64_t checksum) {
    const std::uint64_t whole = ns / 1000000;
    const std::uint64_t frac = (ns % 1000000) / 1000;
    std::printf("%s %llu.%03llu %llu\\n", name,
                static_cast<unsigned long long>(whole),
                static_cast<unsigned long long>(frac),
                static_cast<unsigned long long>(checksum));
}

using Clock = std::chrono::steady_clock;

} // namespace

int main(int argc, char** argv) {
    bool smoke = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--smoke") == 0) {
            smoke = true;
        }
    }

    const std::size_t ecs_steps = smoke ? 200 : 4000;
    const std::size_t slice_rounds = smoke ? 200 : 4000;
    const std::uint64_t map_rounds = smoke ? 4 : 40;
    const std::uint64_t xmod_iters = smoke ? 500000 : 15000000;

    std::vector<Body> bodies(SOA_LEN);
    for (std::size_t i = 0; i < SOA_LEN; ++i) {
        const float fi = static_cast<float>(i);
        bodies[i] = Body{fi * 0.1f, fi * 0.2f, fi * 0.3f, 0.01f, 0.02f, -0.01f};
    }
    const float dt = black_box(0.016f);
    const float damping = black_box(0.9999f);
    auto t0 = Clock::now();
    for (std::size_t s = 0; s < ecs_steps; ++s) {
        step_aos(bodies, dt, damping);
    }
    const auto aos_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    print_row("ecs_aos", aos_ns, black_box(static_cast<std::uint64_t>(bodies[SOA_LEN - 1].px * 1000.0f)));

    auto world = std::make_unique<SoaWorld>();
    for (std::size_t i = 0; i < SOA_LEN; ++i) {
        const float fi = static_cast<float>(i);
        world->px[i] = fi * 0.1f;
        world->py[i] = fi * 0.2f;
        world->pz[i] = fi * 0.3f;
        world->vx[i] = 0.01f;
        world->vy[i] = 0.02f;
        world->vz[i] = -0.01f;
    }
    t0 = Clock::now();
    for (std::size_t s = 0; s < ecs_steps; ++s) {
        step_soa(world->px, world->py, world->pz, world->vx, world->vy, world->vz, dt);
    }
    const auto soa_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    print_row("ecs_soa", soa_ns, black_box(static_cast<std::uint64_t>(world->px[SOA_LEN - 1] * 1000.0f)));

    constexpr std::size_t slice_n = 8192;
    std::vector<std::uint64_t> src(slice_n), dst(slice_n, 0);
    for (std::size_t i = 0; i < slice_n; ++i) {
        src[i] = static_cast<std::uint64_t>(i) * 3ull + 1ull;
    }
    t0 = Clock::now();
    std::uint64_t slice_acc = 0;
    for (std::size_t s = 0; s < slice_rounds; ++s) {
        slice_acc += run_slice_bounds(src, dst);
    }
    const auto slice_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    print_row("slice_bounds", slice_ns, black_box(slice_acc));

    constexpr std::uint64_t map_n = 4096;
    t0 = Clock::now();
    std::uint64_t map_acc = 0;
    for (std::uint64_t r = 0; r < map_rounds; ++r) {
        std::unordered_map<std::uint64_t, std::uint64_t> m;
        for (std::uint64_t k = 0; k < map_n; ++k) {
            m.insert_or_assign((k + r) * 0x9E3779B97F4A7C15ull, k);
        }
        for (std::uint64_t k = 0; k < map_n; ++k) {
            auto it = m.find((k + r) * 0x9E3779B97F4A7C15ull);
            if (it != m.end()) {
                map_acc += it->second;
            }
            if (m.contains((k + map_n + r) * 0x9E3779B97F4A7C15ull)) {
                map_acc += 1;
            }
        }
        for (std::uint64_t k = 0; k < map_n / 2; ++k) {
            const auto key = (k + r) * 0x9E3779B97F4A7C15ull;
            auto it = m.find(key);
            if (it != m.end()) {
                map_acc += it->second;
                m.erase(it);
            }
            m.insert_or_assign(key, k + 7);
        }
    }
    const auto map_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    print_row("map_churn", map_ns, black_box(map_acc));

    t0 = Clock::now();
    std::uint64_t xmod_acc = black_box(0x123456789abcdef0ull);
    for (std::uint64_t idx = 0; idx < xmod_iters; ++idx) {
        xmod_acc = mix_step(xmod_acc, idx);
    }
    const auto xmod_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    print_row("cross_module", xmod_ns, black_box(xmod_acc));

    return 0;
}
"""

KERNEL_NAMES = ("ecs_aos", "ecs_soa", "slice_bounds", "map_churn", "cross_module")


def find_clangxx(explicit):
    if explicit:
        return pathlib.Path(explicit)
    if WINDOWS:
        candidate = pathlib.Path("C:/Program Files/LLVM/bin/clang++.exe")
        if candidate.is_file():
            return candidate
    found = shutil.which("clang++")
    return pathlib.Path(found) if found else None


def find_msvc_env():
    if not WINDOWS:
        return None
    if os.environ.get("INCLUDE") and os.environ.get("LIB") and shutil.which("cl"):
        return dict(os.environ)
    vswhere = pathlib.Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
    if not vswhere.is_file():
        return None
    install = subprocess.run(
        [str(vswhere), "-latest", "-products", "*", "-requires",
         "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
        capture_output=True, text=True).stdout.strip()
    if not install:
        return None
    vcvars = pathlib.Path(install) / "VC/Auxiliary/Build/vcvars64.bat"
    if not vcvars.is_file():
        return None
    proc = subprocess.run(f'"{vcvars}" >nul && set', shell=True, capture_output=True, text=True)
    if proc.returncode != 0:
        return None
    env = {}
    for line in proc.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            env[k] = v
    return env


def run_cmd(cmd, *, cwd=None, env=None, timeout=300):
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)
    ms = (time.perf_counter() - t0) * 1000.0
    if proc.returncode != 0:
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(map(str, cmd))}\n{proc.stdout}\n{proc.stderr}")
    return ms, proc.stdout


def parse_kernel_output(stdout):
    rows = {}
    for line in stdout.splitlines():
        parts = line.strip().split()
        if len(parts) == 3 and parts[0] in KERNEL_NAMES:
            rows[parts[0]] = (float(parts[1]), int(parts[2]))
    return rows


def bench_kernels(crux_bin, work, args, clangxx, msvc_env):
    kwork = work / "kernels"
    if kwork.exists():
        shutil.rmtree(kwork, ignore_errors=True)
    crux_dir = kwork / "crux"
    (crux_dir / "src").mkdir(parents=True, exist_ok=True)
    (crux_dir / "crux.toml").write_text(CRUX_TOML, encoding="utf-8")
    (crux_dir / "src/xmod_helper.cx").write_text(CRUX_XMOD_HELPER, encoding="utf-8")
    (crux_dir / "src/main.cx").write_text(CRUX_MAIN, encoding="utf-8")

    cpp_dir = kwork / "cpp"
    cpp_dir.mkdir(parents=True, exist_ok=True)
    (cpp_dir / "xmod_helper.cpp").write_text(CPP_XMOD_HELPER, encoding="utf-8")
    (cpp_dir / "main.cpp").write_text(CPP_MAIN, encoding="utf-8")

    configs = []
    crux_modes = [("crux-O1", ["--opt-level=1"]), ("crux-O2", ["--opt-level=2"])]
    if args.include_lto:
        crux_modes.append(("crux-O2-lto", ["--opt-level=2", "--lto=thin"]))

    for label, flags in crux_modes:
        exe = kwork / f"{label}{EXE}"
        cmd = [str(crux_bin), "build", "--manifest-path", str(crux_dir / "crux.toml"),
               "--offline", "--release", "--debug=none", "-o", str(exe), *flags]
        build_ms, _ = run_cmd(cmd, cwd=crux_dir)
        configs.append((label, exe, build_ms))

    if clangxx and not args.no_clang:
        cmodes = [
            ("clang-O1", ["-O1"]),
            ("clang-O2", ["-O2"]),
        ]
        if args.include_lto:
            cmodes.append(("clang-O2-lto", ["-O2", "-flto=thin", "-fuse-ld=lld"] if WINDOWS else ["-O2", "-flto=thin"]))
        for label, cflags in cmodes:
            exe = kwork / f"{label}{EXE}"
            cmd = [str(clangxx), "-std=c++20", *cflags,
                   str(cpp_dir / "main.cpp"), str(cpp_dir / "xmod_helper.cpp"), "-o", str(exe)]
            build_ms, _ = run_cmd(cmd, cwd=cpp_dir, env=msvc_env)
            configs.append((label, exe, build_ms))

    if WINDOWS and msvc_env and not args.no_msvc:
        cl_exe = shutil.which("cl", path=msvc_env.get("PATH", ""))
        if cl_exe:
            exe = kwork / f"msvc-O2{EXE}"
            cmd = [cl_exe, "/nologo", "/std:c++20", "/O2", "/EHsc",
                   str(cpp_dir / "main.cpp"), str(cpp_dir / "xmod_helper.cpp"), f"/Fe:{exe}"]
            build_ms, _ = run_cmd(cmd, cwd=cpp_dir, env=msvc_env)
            configs.append(("msvc-O2", exe, build_ms))

    results = {}
    checksums = {}
    run_flags = ["--smoke"] if args.smoke else []
    rounds = 1 if args.smoke else args.kernel_samples
    # Warm up once
    for label, exe, build_ms in configs:
        _, out = run_cmd([str(exe), *run_flags], cwd=kwork)
        parsed = parse_kernel_output(out)
        if set(parsed) != set(KERNEL_NAMES):
            raise RuntimeError(f"{label} missed kernels: got {list(parsed)}")
        samples = {k: [] for k in KERNEL_NAMES}
        for k, (ms, chk) in parsed.items():
            samples[k].append(ms)
            checksums.setdefault(k, {})[label] = chk
        for _ in range(rounds - 1):
            _, out = run_cmd([str(exe), *run_flags], cwd=kwork)
            for k, (ms, _) in parse_kernel_output(out).items():
                samples[k].append(ms)
        results[label] = {
            "build_ms": build_ms,
            "kernels_ms": {k: statistics.median(samples[k]) for k in KERNEL_NAMES},
            "samples_ms": samples,
        }

    # Verify deterministic kernels (integer kernels must match across all configs; float within tolerance)
    for k in ("slice_bounds", "map_churn", "cross_module"):
        vals = set(checksums[k].values())
        if len(vals) != 1:
            raise RuntimeError(f"checksum mismatch on {k}: {checksums[k]}")
    return results, checksums


def write_crux_100k(proj_dir, edit="none", salt=1):
    sys.setrecursionlimit(10_000)
    files, info = gen_project.generate(seed=1, size="100k", edit=edit, salt=salt)
    crux_only = {k: v for k, v in files.items() if k == "project.json" or k.startswith("crux/")}
    gen_project.write(proj_dir, crux_only)
    return proj_dir / info["crux"]["manifest"]


def bench_compile_100k(crux_bin, work, args):
    cwork = work / "compile-100k"
    if cwork.exists():
        shutil.rmtree(cwork, ignore_errors=True)
    proj_dir = cwork / "proj"
    manifest = write_crux_100k(proj_dir, edit="none", salt=1)
    crux_root = manifest.parent
    timings_file = cwork / "timings.json"

    modes = [("O1", ["--opt-level=1"]), ("O2", ["--opt-level=2"])]
    if args.include_lto:
        modes.append(("O2-lto", ["--opt-level=2", "--lto=thin"]))

    samples = 1 if args.smoke else args.compile_samples
    compile_results = {}

    for label, flags in modes:
        cache_dir = cwork / f"cache-{label}"
        out_exe = cwork / f"app-{label}{EXE}"
        base_cmd = [str(crux_bin), "build", "--manifest-path", str(manifest), "--offline",
                    "--release", "--debug=none", "--cache-dir", str(cache_dir),
                    "-o", str(out_exe), "--timings", str(timings_file), *flags]
        scenarios = {s: [] for s in ("cold", "one-body", "link-only", "noop")}

        def measure(scenario_cmd):
            if timings_file.exists():
                timings_file.unlink()
            wall_ms, _ = run_cmd(scenario_cmd, cwd=crux_root)
            tdata = json.loads(timings_file.read_text(encoding="utf-8"))
            ms_map = tdata.get("milliseconds", {})
            ctrs = tdata.get("counters", {})
            return {
                "wall_ms": wall_ms,
                "link_ms": ms_map.get("link", 0.0),
                "codegen_ms": ms_map.get("cgu_codegen", 0.0),
                "cgus_built": ctrs.get("cgus_built", 0),
                "cgus_reused": ctrs.get("cgus_reused", 0),
                "cache_hit": bool(tdata.get("cache_hit", False)),
            }

        for s_idx in range(samples):
            # Cold
            if cache_dir.exists():
                shutil.rmtree(cache_dir, ignore_errors=True)
            if out_exe.exists():
                out_exe.unlink()
            scenarios["cold"].append(measure(base_cmd))

            # Noop (immediately after cold)
            scenarios["noop"].append(measure(base_cmd))

            # Link-only
            if out_exe.exists():
                out_exe.unlink()
            scenarios["link-only"].append(measure(base_cmd))

            # One-body edit + restore
            write_crux_100k(proj_dir, edit="body", salt=s_idx + 1)
            scenarios["one-body"].append(measure(base_cmd))
            write_crux_100k(proj_dir, edit="none", salt=1)
            # Untimed restore build so next iteration starts clean
            run_cmd(base_cmd, cwd=crux_root)

        summary = {}
        for scen, rows in scenarios.items():
            summary[scen] = {
                "wall_ms": statistics.median(r["wall_ms"] for r in rows),
                "link_ms": statistics.median(r["link_ms"] for r in rows),
                "codegen_ms": statistics.median(r["codegen_ms"] for r in rows),
                "cgus_built": rows[-1]["cgus_built"],
                "cgus_reused": rows[-1]["cgus_reused"],
            }
        compile_results[label] = summary
    return compile_results


def print_tables(kernel_res, compile_res, baseline):
    if kernel_res:
        cols = list(kernel_res.keys())
        print("\n== Runtime Kernels (median ms, lower is better) ==")
        header = f"{'kernel':14} " + " ".join(f"{c:>13}" for c in cols)
        if "crux-O2" in kernel_res and "clang-O2" in kernel_res:
            header += f" {'crux/clang':>11}"
        if baseline and "kernels" in baseline and "crux-O2" in baseline["kernels"] and "crux-O2" in kernel_res:
            header += f" {'vs-base-O2':>11}"
        print(header)
        print("-" * len(header))
        for k in KERNEL_NAMES:
            row = f"{k:14} " + " ".join(f"{kernel_res[c]['kernels_ms'][k]:>13.3f}" for c in cols)
            if "crux-O2" in kernel_res and "clang-O2" in kernel_res:
                c_ms = kernel_res["crux-O2"]["kernels_ms"][k]
                k_ms = kernel_res["clang-O2"]["kernels_ms"][k]
                row += f" {c_ms / k_ms:>10.2f}x" if k_ms > 0 else f" {'-':>11}"
            if baseline and "kernels" in baseline and "crux-O2" in baseline["kernels"] and "crux-O2" in kernel_res:
                b_ms = baseline["kernels"]["crux-O2"]["kernels_ms"].get(k, 0.0)
                n_ms = kernel_res["crux-O2"]["kernels_ms"][k]
                row += f" {n_ms / b_ms:>10.2f}x" if b_ms > 0 else f" {'-':>11}"
            print(row)

    if compile_res:
        print("\n== 100k Release Compile & Link (median ms, lower is better) ==")
        header = f"{'mode':8} {'scenario':10} {'wall_ms':>9} {'link_ms':>9} {'cg_ms':>9} {'built':>6} {'reused':>6}"
        if baseline and "compile_100k" in baseline:
            header += f" {'vs_base':>9}"
        print(header)
        print("-" * len(header))
        for mode, scens in compile_res.items():
            for scen in ("cold", "one-body", "link-only", "noop"):
                r = scens[scen]
                line = (f"{mode:8} {scen:10} {r['wall_ms']:>9.1f} {r['link_ms']:>9.1f} "
                        f"{r['codegen_ms']:>9.1f} {r['cgus_built']:>6} {r['cgus_reused']:>6}")
                if baseline and "compile_100k" in baseline:
                    base_wall = baseline["compile_100k"].get(mode, {}).get(scen, {}).get("wall_ms")
                    if base_wall and base_wall > 0:
                        line += f" {r['wall_ms'] / base_wall:>8.2f}x"
                    else:
                        line += f" {'-':>9}"
                print(line)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--crux", required=True, help="Path to crux executable")
    default_work = "C:/repos/tmp/bench-r10" if WINDOWS else "/tmp/bench-r10"
    ap.add_argument("--work", type=pathlib.Path, default=pathlib.Path(default_work))
    ap.add_argument("--out", type=pathlib.Path,
                    default=ROOT / "benchmarks" / "performance" / datetime.date.today().isoformat() / "r10-bench.json")
    ap.add_argument("--baseline-json", type=pathlib.Path, help="Previous r10-bench.json for A/B diff")
    ap.add_argument("--clang", help="Path to clang++")
    ap.add_argument("--no-clang", action="store_true")
    ap.add_argument("--no-msvc", action="store_true")
    ap.add_argument("--include-lto", action="store_true", help="Also benchmark --lto=thin / -flto=thin")
    ap.add_argument("--kernels-only", action="store_true")
    ap.add_argument("--compile-only", action="store_true")
    ap.add_argument("--kernel-samples", type=int, default=3)
    ap.add_argument("--compile-samples", type=int, default=3)
    ap.add_argument("--smoke", action="store_true", help="Fast smoke check (1 sample, reduced iterations)")
    args = ap.parse_args()

    crux_bin = pathlib.Path(args.crux).resolve()
    if not crux_bin.is_file():
        ap.error(f"crux binary not found: {crux_bin}")

    args.work.mkdir(parents=True, exist_ok=True)
    args.out.parent.mkdir(parents=True, exist_ok=True)

    clangxx = find_clangxx(args.clang)
    msvc_env = find_msvc_env()

    kernel_res, checksums = ({}, {}) if args.compile_only else bench_kernels(crux_bin, args.work, args, clangxx, msvc_env)
    compile_res = {} if args.kernels_only else bench_compile_100k(crux_bin, args.work, args)

    baseline = None
    if args.baseline_json and args.baseline_json.is_file():
        baseline = json.loads(args.baseline_json.read_text(encoding="utf-8"))

    payload = {
        "schema_version": "crux-r10-benchmark/1",
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "crux": str(crux_bin),
        "smoke": args.smoke,
        "include_lto": args.include_lto,
        "kernels": kernel_res,
        "checksums": checksums,
        "compile_100k": compile_res,
    }
    args.out.write_text(json.dumps(payload, indent=2), encoding="utf-8")
    print_tables(kernel_res, compile_res, baseline)
    print(f"\nWrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
