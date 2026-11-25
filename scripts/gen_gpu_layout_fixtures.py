"""Regenerate tests/fixtures/gpu_layout/cases.json (H3.4a, layout-control.md "GPU check", D815).

Offline oracle: each case is a GLSL buffer block compiled by the Vulkan SDK's glslangValidator
(std140 / std430 / scalar via GL_EXT_scalar_block_layout) and reflected by spirv-reflect; the
reflected offset and array stride of every block member land in the fixture next to the Crux
`@layout::gpu` twin and the verdict the checker must give ("ok" = CPU layout equals the oracle,
"E0841" = it differs). ctest never runs a shader tool: test_gpu_layout_fixtures reads the JSON.

Usage: python scripts/gen_gpu_layout_fixtures.py [--sdk C:/VulkanSDK/<ver>] [--check]
Run it when a case or a rule changes; --check fails when the committed JSON is stale.
"""

import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "tests" / "fixtures" / "gpu_layout" / "cases.json"

# 16-bit float cases (H7.3g) enable float16_t / bfloat16_t in the shader.
F16 = ("#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require\n"
       "#extension GL_EXT_shader_16bit_storage : require")
BF16 = F16 + "\n#extension GL_EXT_bfloat16 : require"
I16 = ("#extension GL_EXT_shader_explicit_arithmetic_types_int16 : require\n"
       "#extension GL_EXT_shader_16bit_storage : require")

# name, rule, GLSL declarations before the block, GLSL block members, Crux declarations
# (the `S` record is the one checked), verdict.
CASES = [
    ("l22_std430", "std430", "", "vec3 p; float w;",
     '@layout::gpu("std430") c struct S { @layout::vec p: f32[3]; w: f32; }', "ok"),
    ("l22_std140", "std140", "", "vec3 p; float w;",
     '@layout::gpu("std140") c struct S { @layout::vec p: f32[3]; w: f32; }', "ok"),
    ("l23_std140", "std140", "", "float xs[8];",
     '@layout::gpu("std140") c struct S { xs: f32[8]; }', "E0841"),
    ("l23b_std140", "std140", "", "float xs[4];",
     '@layout::gpu("std140") c struct S { xs: f32[4]; }', "E0841"),
    ("l23b_std430", "std430", "", "float a; float xs[2];",
     '@layout::gpu("std430") c struct S { a: f32; xs: f32[2]; }', "ok"),
    ("l24_std140", "std140", "struct I { float ia; };", "float a; I i;",
     'c struct I { ia: f32; } @layout::gpu("std140") c struct S { a: f32; i: I; }', "E0841"),
    ("l26_scalar", "scalar", "", "float a; vec3 p;",
     '@layout::gpu("scalar") c struct S { a: f32; @layout::vec p: f32[3]; }', "ok"),
    ("l26_std430", "std430", "", "float a; vec3 p;",
     '@layout::gpu("std430") c struct S { a: f32; @layout::vec p: f32[3]; }', "E0841"),
    ("light_std140", "std140", "struct Light { vec4 pos; vec4 color; };",
     "float t; Light l; Light lights[2]; double m;",
     '@layout::gpu("std140") c struct Light { @layout::vec pos: f32[4];'
     ' @layout::vec color: f32[4]; }'
     ' @layout::gpu("std140") c struct S { t: f32; _pad: u32[3]; l: Light;'
     ' lights: Light[2]; m: f64; }', "ok"),
    ("tail_std140", "std140", "struct I { float ia; };", "I i; float b;",
     'c struct I { ia: f32; } @layout::gpu("std140") c struct S { i: I; b: f32; }', "E0841"),
    ("dvec3_std430", "std430", "", "dvec3 d; double e;",
     '@layout::gpu("std430") c struct S { @layout::vec d: f64[3]; e: f64; }', "ok"),
    ("vec2_std140", "std140", "", "float a; vec2 v;",
     '@layout::gpu("std140") c struct S { a: f32; @layout::vec v: f32[2]; }', "E0841"),
    ("ivec4_std430", "std430", "", "uint n; uint _a; uint _b; uint _c; ivec4 v; int arr[3];",
     '@layout::gpu("std430") c struct S { n: u32; _a: u32; _b: u32; _c: u32;'
     ' @layout::vec v: i32[4]; arr: i32[3]; }', "ok"),
    # H7.3g (D-C62): f16 = float16_t, bf16 = bfloat16_t (GL_EXT_bfloat16), 2 / 2 scalars.
    ("f16_std430", "std430", F16, "float16_t h; float a; float16_t k; f16vec2 v;",
     '@layout::gpu("std430") c struct S { h: f16; _p: u16; a: f32; k: f16; _q: u16;'
     ' @layout::vec v: f16[2]; }', "ok"),
    ("f16_scalar", "scalar", F16, "float16_t h; float16_t k; float a; float16_t xs[3];",
     '@layout::gpu("scalar") c struct S { h: f16; k: f16; a: f32; xs: f16[3]; }', "ok"),
    ("bf16_scalar", "scalar", BF16, "bfloat16_t b; bfloat16_t c; float a; bfloat16_t d;",
     '@layout::gpu("scalar") c struct S { b: bf16; c: bf16; a: f32; d: bf16; }', "ok"),
    ("f16_std140", "std140", F16, "float16_t h; float16_t xs[2];",
     '@layout::gpu("std140") c struct S { h: f16; xs: f16[2]; }', "E0841"),
    # H7.3g (D901): Simd<T, 2 | 4> = vecN, CPU size / align == GPU; Simd<T, 3> is 16 bytes vs
    # vec3 12 (the next member packs at +12 on the GPU).
    ("simd_std140", "std140", "", "float a; vec2 v; vec4 w; ivec4 i;",
     '@layout::gpu("std140") c struct S { a: f32; _p: u32; v: f32x2; w: f32x4; i: i32x4; }',
     "ok"),
    ("simd_std430", "std430", F16, "f16vec4 h; vec2 v; float a; uvec2 u;",
     '@layout::gpu("std430") c struct S { h: f16x4; v: f32x2; a: f32; _p: u32; u: u32x2; }',
     "ok"),
    ("simd_scalar", "scalar", F16, "vec4 w; f16vec2 h; float b;",
     '@layout::gpu("scalar") c struct S { w: f32x4; h: Simd<f16, 2>; b: f32; }', "ok"),
    ("simd_f64x4_std430", "std430", "", "dvec4 d; double e; dvec2 f;",
     '@layout::gpu("std430") c struct S { d: f64x4; e: f64; _p: u64; f: f64x2; }', "ok"),
    ("simd_f32x3_std430", "std430", "", "vec3 v; float a;",
     '@layout::gpu("std430") c struct S { v: Simd<f32, 3>; a: f32; }', "E0841"),
    # HX1.5: f64 arrays (std140 rounds the stride to 16), 16-bit integer storage, packed and
    # `@layout::align` records under a gpu rule.
    ("f64arr_std140", "std140", "", "double a; double ds[2];",
     '@layout::gpu("std140") c struct S { a: f64; ds: f64[2]; }', "E0841"),
    ("f64arr_std430", "std430", "", "double a; double ds[2];",
     '@layout::gpu("std430") c struct S { a: f64; ds: f64[2]; }', "ok"),
    ("i16_std430", "std430", I16, "int16_t a; int16_t b; int c; i16vec2 v; uint16_t u;",
     '@layout::gpu("std430") c struct S { a: i16; b: i16; c: i32; @layout::vec v: i16[2];'
     ' u: u16; }', "ok"),
    ("packed_std430", "std430", "", "float a; uint b; vec2 v;",
     '@layout::packed @layout::gpu("std430") c struct S { a: f32; b: u32;'
     ' @layout::vec v: f32[2]; }', "ok"),
    ("align_std430", "std430", "", "float a; layout(offset = 16) float b;",
     '@layout::gpu("std430") c struct S { a: f32; @layout::align(16) b: f32; }', "ok"),
    ("align_rec_std140", "std140", "struct I { float ia; };", "float a; I i;",
     '@layout::align(16) c struct I { ia: f32; } @layout::gpu("std140") c struct S { a: f32;'
     ' i: I; }', "ok"),
]


def find_tool(name, sdk):
    roots = [sdk] if sdk else []
    if os.environ.get("VULKAN_SDK"):
        roots.append(os.environ["VULKAN_SDK"])
    roots += sorted(glob.glob("C:/VulkanSDK/*"), reverse=True)
    for root in roots:
        for sub in ("Bin", "bin"):
            for ext in (".exe", ""):
                path = Path(root) / sub / (name + ext)
                if path.exists():
                    return str(path)
    return shutil.which(name)


def reflect(glslang, reflector, folder, case):
    name, rule, before, members = case[:4]
    layout = "scalar" if rule == "scalar" else rule
    shader = folder / f"{name}.comp"
    shader.write_text(
        "#version 450\n#extension GL_EXT_scalar_block_layout : require\n" + before + "\n"
        f"layout({layout}, set = 0, binding = 0) buffer B {{ {members} }} blk;\n"
        "void main() {}\n")
    spv = folder / f"{name}.spv"
    subprocess.run([glslang, "-V", "--target-env", "vulkan1.2", "-o", str(spv), str(shader)],
                   check=True, capture_output=True, text=True)
    yaml = subprocess.run([reflector, "-y", str(spv)], check=True, capture_output=True,
                          text=True).stdout
    # Block members appear in declaration order before the block variable `blk`; nested struct
    # members are skipped by name (every case names them uniquely, never like a block member).
    wanted = re.findall(r"\b(\w+)\s*(?:\[\d+\])?\s*;", members)
    found = {}
    entry = None
    for line in yaml.splitlines():
        m = re.match(r"\s+name: \"(\w*)\"", line)
        if m:
            entry = m.group(1)
            continue
        m = re.match(r"\s+offset: (\d+)", line)
        if m and entry in wanted and entry not in found:
            found[entry] = {"name": entry, "offset": int(m.group(1))}
            continue
        m = re.match(r"\s+array: \{ dims_count: \d+, dims: \[[^\]]*\], stride: (\d+) \}", line)
        if m and entry in found and "stride" not in found[entry] and int(m.group(1)):
            found[entry]["stride"] = int(m.group(1))
    missing = [w for w in wanted if w not in found]
    if missing:
        raise SystemExit(f"{name}: spirv-reflect gave no offset for {missing}")
    return [found[w] for w in wanted]


def tool_version(tool):
    out = subprocess.run([tool, "--version"], capture_output=True, text=True)
    return (out.stdout or out.stderr).strip().splitlines()[0] if (out.stdout or out.stderr) else ""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--sdk")
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    glslang = find_tool("glslangValidator", args.sdk)
    reflector = find_tool("spirv-reflect", args.sdk)
    if not glslang or not reflector:
        raise SystemExit("needs the Vulkan SDK's glslangValidator + spirv-reflect "
                         "(--sdk or VULKAN_SDK); never installed by this script")
    with tempfile.TemporaryDirectory() as tmp:
        cases = []
        for case in CASES:
            cases.append({"name": case[0], "rule": case[1], "glsl": case[2] + " " + case[3],
                          "crux": case[4], "verdict": case[5],
                          "members": reflect(glslang, reflector, Path(tmp), case)})
    data = {"oracle": "glslangValidator -V + spirv-reflect -y",
            "glslang": tool_version(glslang), "cases": cases}
    text = json.dumps(data, indent=1) + "\n"
    if args.check:
        if not OUT.exists() or json.loads(OUT.read_text())["cases"] != cases:
            print(f"{OUT} is stale; rerun scripts/gen_gpu_layout_fixtures.py")
            return 1
        return 0
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(text, newline="\n")
    print(f"wrote {OUT} ({len(cases)} cases)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
