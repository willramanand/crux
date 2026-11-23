"""ctest bind-c-sdk (R6a.9d, r6a-os-interop.md Steps 9d): `crux bind-c` over real SDK headers
found on the host (never fetched, never vendored): Vulkan (`$VULKAN_SDK`, vulkan_core.h on both
x86_64 triples, vulkan.h + VK_USE_PLATFORM_WIN32_KHR on Windows, + VK_USE_PLATFORM_XCB_KHR on
Linux when xcb headers exist) and the Win32 window subset (windows.h, WIN32_LEAN_AND_MEAN).
Each binding: exit 0, numbers printed (bind ms, output bytes, skips per category), skip
categories limited to the justified set, `cruxc check` passes, and every record's size / align /
field offsets from `cruxc --emit-layout` == clang's (the manifest). Windows run test: a hidden
window (RegisterClassExW / CreateWindowExW / PeekMessageW / DestroyWindow) and vkCreateInstance
through the bindings. A missing SDK is a printed SKIP with its reason, not a failure.

Usage: python -I tests/bind_c/test_bind_c_sdk.py <crux> <cruxc> <work_dir>
"""
import json
import os
import re
import shutil
import subprocess
import sys
import time
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import vendor_c  # noqa: E402

WINDOWS = os.name == "nt"
EXE = ".exe" if WINDOWS else ""
# Every skip category a binding may report, with why it stays (notes `### R6a.9d`).
JUSTIFIED = {
    # String / type / expression macros (VK_KHR_SURFACE_EXTENSION_NAME, VKAPI_PTR): no C string
    # constant form yet.
    "macro: E0606 not an integer or floating constant",
    # VK_MAKE_API_VERSION etc.: function-like macros have no binding (Crux fns by hand).
    "macro: function-like macros are not bound",
}
WIN32_NEEDED = ("RegisterClassExW", "UnregisterClassW", "CreateWindowExW", "DestroyWindow",
                "PeekMessageW", "TranslateMessage", "DispatchMessageW", "DefWindowProcW",
                "GetModuleHandleW", "ShowWindow", "AdjustWindowRectEx", "GetClientRect")
# Layout samples checked again from Crux code in the run test (memory::size_of / offset_of).
SAMPLES = {"vk": ("VkApplicationInfo", "VkInstanceCreateInfo", "VkClearValue", "VkExtent2D",
                  "VkClearColorValue", "VkAllocationCallbacks", "VkWin32SurfaceCreateInfoKHR"),
           "win": ("tagWNDCLASSEXW", "tagMSG", "tagRECT")}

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


def clang_builtin_include():
    clang = vendor_c.find_tool(None, ["clang"])
    resource = subprocess.run([clang, "-print-resource-dir"], capture_output=True, text=True,
                              timeout=60).stdout.strip()
    return Path(resource) / "include"


def windows_roots():
    """(bound, system) include roots of the Windows SDK + MSVC from the developer INCLUDE."""
    env = vendor_c.msvc_environment()
    dirs = [Path(d) for d in env.get("INCLUDE", "").split(";") if d and Path(d).is_dir()]
    bound = [d for d in dirs if d.name.lower() in ("um", "shared")]
    system = [d for d in dirs if d.name.lower() in ("ucrt",) or "msvc" in str(d).lower()]
    return bound, system


def bind(crux, work, name, header, module, target, args):
    out = work / f"{name}.cx"
    start = time.perf_counter()
    result = subprocess.run([str(crux), "bind-c", "--header", str(header), "--module", module,
                             "--target", target, "--out", str(out), *args],
                            capture_output=True, text=True, timeout=600)
    ms = int((time.perf_counter() - start) * 1000)
    if not expect(f"{name}: bind-c exits 0", result.returncode == 0, result.stderr):
        return None
    skips = {}
    for line in result.stderr.splitlines():
        found = re.match(r"warning: bind-c: not bound: ([a-z -]+) \S+: (.*)$", line)
        if found:
            reason = re.sub(r"^uses (typedef|struct|union|enum) \S+,", r"uses \1 <dep>,", found[2])
            key = f"{found[1]}: {reason}"
            skips[key] = skips.get(key, 0) + 1
    text = out.read_text(encoding="utf-8")
    print(f"STAT {name} target={target} bind_ms={ms} bytes={len(text.encode())} "
          f"items={text.count(chr(10) + 'pub ')} skips={sum(skips.values())}")
    for key, count in sorted(skips.items(), key=lambda kv: -kv[1]):
        print(f"STAT {name}   {count:5d} {key}")
    return out, skips


def check_and_parity(cruxc, work, name, out, module, target):
    """`cruxc check` of an importer + every record's Crux layout == the manifest's clang layout."""
    app = work / f"check-{name}"
    app.mkdir()
    shutil.copy(out, app / f"{module}.cx")
    (app / "main.cx").write_text(f"module app;\nimport {module};\nfn main(): i32 {{\n"
                                 "    return 0;\n}\n", encoding="utf-8")
    layout = work / f"{name}.layout.json"
    start = time.perf_counter()
    checked = subprocess.run([str(cruxc), "check", str(app / "main.cx"), "--target", target,
                              "--emit-layout", str(layout), "--error-limit", "0"],
                             capture_output=True, text=True, timeout=600)
    ms = int((time.perf_counter() - start) * 1000)
    print(f"STAT {name} check_ms={ms}")
    if not expect(f"{name}: cruxc check ({target}) passes", checked.returncode == 0,
                  checked.stdout + checked.stderr):
        return
    crux = {r["name"].split(".", 1)[1]: r for r in json.loads(layout.read_text())["records"]
            if r["name"].startswith(module + ".")}
    manifest = tomllib.loads(out.with_suffix(".bind-c.toml").read_text(encoding="utf-8"))
    records = [i for i in manifest.get("item", []) if i["kind"] in ("struct", "union")]
    diffs = []
    for item in records:
        mine = crux.get(item["name"])
        if mine is None:
            diffs.append(f"{item['name']}: no Crux layout")
            continue
        if (mine["size"], mine["align"]) != (item["size"], item["align"]):
            diffs.append(f"{item['name']}: size/align {mine['size']}/{mine['align']} != "
                         f"clang {item['size']}/{item['align']}")
        offsets = {f["name"]: f["offset"] for f in mine["fields"]}
        for field in item.get("fields", []):
            if "bits" in field:
                continue  # bit-fields: storage checked through the record size
            if offsets.get(field["name"]) != field["offset_bits"] // 8:
                diffs.append(f"{item['name']}.{field['name']}: offset "
                             f"{offsets.get(field['name'])} != clang {field['offset_bits'] // 8}")
    print(f"STAT {name} layout_records={len(records)} diffs={len(diffs)}")
    expect(f"{name}: layout parity with clang ({len(records)} records)", not diffs,
           "\n".join(diffs[:40]))
    return manifest


def justified(name, skips, extra=()):
    unknown = sorted(set(skips) - JUSTIFIED - set(extra))
    expect(f"{name}: every skip category justified", not unknown, "\n".join(unknown))


def layout_checks(manifests):
    lines = []
    code = 60
    for module, names in SAMPLES.items():
        items = {i["name"]: i for i in manifests[module].get("item", [])}
        for name in names:
            item = items.get(name)
            if not expect(f"sample record {module}::{name} bound", item is not None):
                continue
            lines.append(f"    if (memory::size_of<{module}::{name}>() != {item['size']} || "
                         f"memory::align_of<{module}::{name}>() != {item['align']}) "
                         f"{{ return {code}; }}")
            code += 1
            for field in item.get("fields", []):
                if "bits" in field:
                    continue
                lines.append(f"    if (memory::offset_of<{module}::{name}>(.{field['name']})"
                             f" != {field['offset_bits'] // 8}) {{ return {code}; }}")
                code += 1
    return "\n".join(lines)


def run_case(cruxc, work, vk_out, win_out, manifests):
    """Windows: hidden window + VkInstance through the bindings (exit 90 = no driver)."""
    app = work / "run"
    app.mkdir()
    shutil.copy(vk_out, app / "vk.cx")
    shutil.copy(win_out, app / "win.cx")
    source = (HERE / "sdk_main.cx").read_text(encoding="utf-8")
    (app / "main.cx").write_text(source.replace("LAYOUT_CHECKS", layout_checks(manifests)),
                                 encoding="utf-8")
    env = vendor_c.msvc_environment()
    libs = work / "vendor" / "sdk"
    libs.mkdir(parents=True)
    names = []
    for lib, dirs in (("user32.lib", env.get("LIB", "").split(";")),
                      ("vulkan-1.lib", [str(Path(os.environ["VULKAN_SDK"]) / "Lib")])):
        found = next((Path(d) / lib for d in dirs if d and (Path(d) / lib).is_file()), None)
        if not expect(f"run: {lib} found", found is not None):
            return
        shutil.copy(found, libs / lib)
        names.append(lib)
    (libs / "ARCHIVES").write_text("\n".join(names) + "\n", encoding="utf-8")
    (libs / "DEPS").write_text("", encoding="utf-8")
    (libs / "NOTICE.txt").write_text("host SDK import libraries (test only)\n", encoding="utf-8")
    run_env = dict(os.environ)
    run_env["CRUX_INTERNAL_VENDOR_ROOT"] = str(work / "vendor")
    run_env["CRUX_INTERNAL_VENDOR_LINKS"] = "app=sdk"
    exe = work / f"sdkapp{EXE}"
    # Unsafe checks off: null HICON / lpszMenuName in non-null `T*` c struct fields (D-C255).
    built = subprocess.run([str(cruxc), "build", str(app / "main.cx"), "-o", str(exe),
                            "--cache-root", str(work / "cache"), "--unsafe-checks=off"],
                           capture_output=True, text=True, timeout=600, cwd=app, env=run_env)
    if not expect("run: Vulkan + Win32 bindings build + link", built.returncode == 0,
                  built.stdout + built.stderr):
        return
    ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    if ran.returncode == 90:
        print("SKIP run: vkCreateInstance failed (loader present, no usable driver); "
              "window + layout checks passed")
        return
    expect("run: layout samples + hidden window + vkCreateInstance (exit 0)",
           ran.returncode == 0, f"exit {ran.returncode}\n{ran.stdout}{ran.stderr}")


def main():
    crux, cruxc, work = (Path(arg).resolve() for arg in sys.argv[1:4])
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    builtin = clang_builtin_include()
    sdk = os.environ.get("VULKAN_SDK")
    vk_include = None
    for candidate in ((Path(sdk) / "Include", Path(sdk) / "include") if sdk else ()) + (
            (Path("/usr/include"),) if not WINDOWS else ()):
        if (candidate / "vulkan" / "vulkan_core.h").is_file():
            vk_include = candidate
            break
    manifests, outputs = {}, {}
    if vk_include is None:
        print("SKIP vulkan: no vulkan/vulkan_core.h ($VULKAN_SDK unset or no headers)")
    else:
        core_args = ["--include", str(vk_include), "--system-include", str(builtin)]
        for target in ("windows-x64", "linux-x64"):
            name = f"vk_core-{target}"
            bound = bind(crux, work, name, vk_include / "vulkan" / "vulkan_core.h", "vk", target,
                         core_args)
            if bound:
                justified(name, bound[1])
                check_and_parity(cruxc, work, name, bound[0], "vk", target)
    if WINDOWS:
        bound_roots, system_roots = windows_roots()
        if not bound_roots:
            print("SKIP win32: no Windows SDK um/shared include directories")
        else:
            win_args = ["--define", "WIN32_LEAN_AND_MEAN", "--define", "UNICODE",
                        "--system-include", str(builtin)]
            for root in bound_roots:
                win_args += ["--include", str(root)]
            for root in system_roots:
                win_args += ["--system-include", str(root)]
            um = next(r for r in bound_roots if r.name.lower() == "um")
            bound = bind(crux, work, "win", um / "Windows.h", "win", "windows-x64", win_args)
            if bound:
                text = bound[0].read_text(encoding="utf-8")
                missing = [f for f in WIN32_NEEDED if f"extern C fn {f}(" not in text]
                expect("win: window / message functions bound", not missing, str(missing))
                manifests["win"] = check_and_parity(cruxc, work, "win", bound[0], "win",
                                                    "windows-x64")
                outputs["win"] = bound[0]
            if vk_include is not None:
                args = ["--include", str(vk_include), "--system-include", str(builtin),
                        "--define", "VK_USE_PLATFORM_WIN32_KHR", "--define",
                        "WIN32_LEAN_AND_MEAN", "--define", "UNICODE"]
                for root in bound_roots + system_roots:
                    args += ["--system-include", str(root)]
                bound = bind(crux, work, "vk_win32", vk_include / "vulkan" / "vulkan.h", "vk",
                             "windows-x64", args)
                if bound:
                    justified("vk_win32", bound[1])
                    text = bound[0].read_text(encoding="utf-8")
                    expect("vk_win32: vkCreateWin32SurfaceKHR bound",
                           "extern C fn vkCreateWin32SurfaceKHR(" in text)
                    manifests["vk"] = check_and_parity(cruxc, work, "vk_win32", bound[0], "vk",
                                                       "windows-x64")
                    outputs["vk"] = bound[0]
        if manifests.get("vk") and manifests.get("win"):
            run_case(cruxc, work, outputs["vk"], outputs["win"], manifests)
        else:
            print("SKIP run: needs both the Vulkan and the Win32 binding")
    elif vk_include is not None and Path("/usr/include/xcb/xcb.h").is_file():
        args = ["--include", str(vk_include), "--include", "/usr/include/xcb", "--sysroot", "/",
                "--system-include", str(builtin), "--system-include",
                "/usr/include/x86_64-linux-gnu", "--define", "VK_USE_PLATFORM_XCB_KHR"]
        bound = bind(crux, work, "vk_xcb", vk_include / "vulkan" / "vulkan.h", "vk", "linux-x64",
                     args)
        if bound:
            justified("vk_xcb", bound[1])
            check_and_parity(cruxc, work, "vk_xcb", bound[0], "vk", "linux-x64")
    else:
        print("SKIP vk_xcb: no /usr/include/xcb/xcb.h on this host")
    if failures:
        print(f"{len(failures)} failure(s)")
        return 1
    print("all bind-c-sdk cases pass")
    return 0


if __name__ == "__main__":
    sys.exit(main())
