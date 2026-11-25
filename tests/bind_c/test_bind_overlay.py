"""ctest bind-c-overlay (H9.3a, native-interop.md "Binding overlays", D-C74): SAL annotations,
vk.xml (scripts/vk_overlay.py) and hand overlay TOML -> manifest pointer contracts; N27 (SAL
length naming no parameter -> unknown + report), N28 (vk `latexmath` length -> unknown; entity
file refused), N29 (overlay vs header -> E0803, nothing written); one refusal per untrusted-input
bound of the overlay reader and the vk.xml reader.

Usage: python -I tests/bind_c/test_bind_overlay.py <crux> <work_dir>
"""
import os
import shutil
import subprocess
import sys
import tomllib
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
FIXTURE = HERE / "fixture"
VK_OVERLAY = REPO / "scripts" / "vk_overlay.py"
TARGET = "windows-x64" if os.name == "nt" else "linux-x64"
failures = []


def expect(name, condition, detail=""):
    if condition:
        print(f"ok   {name}")
    else:
        print(f"FAIL {name}\n{detail[-3000:]}")
        failures.append(name)
    return condition


def bind(crux, header, out, overlay=None):
    args = [str(crux), "bind-c", "--header", str(header), "--module", "fixture", "--target",
            TARGET, "--out", str(out)]
    if overlay is not None:
        args += ["--overlay", str(overlay)]
    return subprocess.run(args, capture_output=True, text=True, timeout=120)


def contracts(manifest):
    doc = tomllib.loads(manifest.read_text(encoding="utf-8"))
    found = {}
    for item in doc.get("item", []):
        if item["kind"] != "function":
            continue
        for part in item.get("params", []):
            if "contract" in part:
                found[(item["c_name"], part["name"])] = (part["contract"], part.get("len", ""))
        if "result_contract" in item:
            found[(item["c_name"], "<result>")] = (item["result_contract"], "")
    return found


def sal_cases(crux, work):
    out = work / "sal" / "sal.cx"
    out.parent.mkdir()
    ran = bind(crux, FIXTURE / "sal.h", out, FIXTURE / "sal-overlay.toml")
    if not expect("SAL fixture + overlay binds", ran.returncode == 0, ran.stderr):
        return
    got = contracts(out.with_suffix(".bind-c.toml"))
    want = {
        ("sal_sum", "values"): ("reads", "count"),
        ("sal_fill", "out"): ("writes", "capacity"),
        ("sal_fill", "label"): ("optional", ""),
        ("sal_copy", "data"): ("reads_bytes", "size"),
        ("sal_copy", "written"): ("nonnull", ""),
        ("sal_blob", "blob"): ("nonnull", ""),
        ("sal_blob", "items"): ("reads", "blob->count"),
        ("sal_bad", "values"): ("unknown", ""),
        ("sal_name", "blob"): ("nonnull", ""),
        ("sal_name", "<result>"): ("nullable", ""),
        ("sal_label", "label"): ("optional", ""),
        ("sal_plain", "p"): ("writes", "n"),
        ("sal_plain", "<result>"): ("nonnull", ""),
    }
    expect("SAL + overlay contracts in the manifest", got == want, f"{got}\n!=\n{want}")
    expect("N27 unresolved SAL length reported, raw decl kept",
           "contract sal_bad: parameter values: _In_reads_(length)" in ran.stderr
           and "pub extern C fn sal_bad(" in out.read_text(encoding="utf-8"), ran.stderr)
    # The raw declarations keep C nullability (D-C74: only wrappers carry contracts).
    expect("raw decls keep T*?", "values: (const c_int*)?" in out.read_text(encoding="utf-8"))
    # N29: the overlay says nonnull where the header says _In_opt_ -> E0803, nothing written.
    conflict = work / "conflict.toml"
    conflict.write_text('schema = 1\n[[param]]\nfunction = "sal_label"\nparam = "label"\n'
                        'contract = "nonnull"\n', encoding="utf-8")
    out2 = work / "conflict" / "sal.cx"
    out2.parent.mkdir()
    ran = bind(crux, FIXTURE / "sal.h", out2, conflict)
    expect("N29 overlay vs _In_opt_ -> E0803, nothing written",
           ran.returncode == 1 and "E0803" in ran.stderr and "sal_label.label" in ran.stderr
           and not out2.exists(), ran.stderr)
    # A length conflict is E0803 too.
    conflict.write_text('schema = 1\n[[param]]\nfunction = "sal_sum"\nparam = "values"\n'
                        'contract = "reads"\nlen = "7"\n', encoding="utf-8")
    ran = bind(crux, FIXTURE / "sal.h", out2, conflict)
    expect("overlay len vs SAL len -> E0803", ran.returncode == 1 and "E0803" in ran.stderr,
           ran.stderr)


def overlay_refusals(crux, work):
    cases = {
        "unknown key": 'schema = 1\n[[param]]\nfunction = "f"\nparam = "p"\ncontract = "nonnull"'
                       '\nowner = "x"\n',
        "unknown top key": 'schema = 1\nextra = 1\n',
        "schema": 'schema = 2\n',
        "bad contract": 'schema = 1\n[[param]]\nfunction = "f"\nparam = "p"\ncontract = "maybe"\n',
        "reads without len": 'schema = 1\n[[param]]\nfunction = "f"\nparam = "p"\n'
                             'contract = "reads"\n',
        "len on nonnull": 'schema = 1\n[[param]]\nfunction = "f"\nparam = "p"\n'
                          'contract = "nonnull"\nlen = "n"\n',
        "bad len": 'schema = 1\n[[param]]\nfunction = "f"\nparam = "p"\ncontract = "reads"\n'
                   'len = "n + 1"\n',
        "non-identifier": 'schema = 1\n[[param]]\nfunction = "f;rm"\nparam = "p"\n'
                          'contract = "nonnull"\n',
        "duplicate": 'schema = 1\n' + '[[param]]\nfunction = "f"\nparam = "p"\n'
                     'contract = "nonnull"\n' * 2,
        "invalid TOML": 'schema = = 1\n',
        "control chars": 'schema = 1\n[[interface]]\nname = "I"\nshare = "a\\u001bb"\n',
        "not tables": 'schema = 1\nparam = 3\n',
        # H9.6 security pass: each string / count bound of the reader, one over.
        "citation over 1024 bytes": 'schema = 1\n[[interface]]\nname = "I"\nshare = "' +
                                    "a" * 1025 + '"\n',
        "name over 1024 bytes": 'schema = 1\n[[interface]]\nname = "' + "I" * 1025 +
                                '"\nshare = "c"\n',
        "over 262144 entries": 'schema = 1\nstatus = [' +
                               '{interface="I",method="M"},' * 262145 + ']\n',
    }
    for name, text in cases.items():
        overlay = work / "bad.toml"
        overlay.write_text(text, encoding="utf-8")
        out = work / "refused" / "sal.cx"
        out.parent.mkdir(exist_ok=True)
        ran = bind(crux, FIXTURE / "sal.h", out, overlay)
        expect(f"overlay refused: {name}", ran.returncode == 1 and "--overlay" in ran.stderr
               and not out.exists(), ran.stderr)
    # Size bound: one byte over 8 MiB is refused before parsing.
    overlay = work / "big.toml"
    overlay.write_text("schema = 1\n" + "#" * (8 * 1024 * 1024), encoding="utf-8")
    ran = bind(crux, FIXTURE / "sal.h", work / "refused" / "sal.cx", overlay)
    expect("overlay refused: over 8 MiB", ran.returncode == 1 and "8 MiB" in ran.stderr,
           ran.stderr)


def vk(work, xml_text=None, source=None):
    xml = source or work / "vk.xml"
    if xml_text is not None:
        xml.write_text(xml_text, encoding="utf-8")
    out = work / "vk.toml"
    if out.exists():
        out.unlink()
    ran = subprocess.run([sys.executable, "-I", str(VK_OVERLAY), str(xml), str(out)],
                         capture_output=True, text=True, timeout=120)
    return ran, out


def vk_cases(crux, work):
    ran, toml_out = vk(work, source=FIXTURE / "vk-trimmed.xml")
    if not expect("vk_overlay on the trimmed registry", ran.returncode == 0, ran.stderr):
        return
    expect("N28 latexmath len -> unknown + report",
           "vkCmdSetSampleMaskEXT.pSampleMask" in ran.stderr and "latexmath" in ran.stderr,
           ran.stderr)
    out = work / "vkb" / "vk.cx"
    out.parent.mkdir()
    ran = bind(crux, FIXTURE / "vk-overlay.h", out, toml_out)
    if not expect("vk overlay applies in bind-c", ran.returncode == 0, ran.stderr):
        return
    got = contracts(out.with_suffix(".bind-c.toml"))
    want = {
        ("vkEnumerateInstanceLayerProperties", "pPropertyCount"): ("nonnull", ""),
        ("vkEnumerateInstanceLayerProperties", "pProperties"): ("writes", "pPropertyCount"),
        ("vkCmdBindVertexBuffers", "pBuffers"): ("reads", "bindingCount"),
        ("vkCmdBindVertexBuffers", "pOffsets"): ("reads", "bindingCount"),
        ("vkCmdSetSampleMaskEXT", "pSampleMask"): ("unknown", ""),
        ("vkSetLabel", "pName"): ("cstring", ""),
    }
    expect("vk.xml len / optional contracts in the manifest", got == want,
           f"{got}\n!=\n{want}")
    expect("N28 unknown overlay contract reported by bind-c",
           "vkCmdSetSampleMaskEXT: parameter pSampleMask: overlay marks it unknown" in ran.stderr,
           ran.stderr)
    # Untrusted vk.xml: each bound refuses (exit 1, nothing written).
    laughs = ('<?xml version="1.0"?>\n<!DOCTYPE lolz [<!ENTITY lol "lol">'
              '<!ENTITY lol2 "&lol;&lol;&lol;&lol;&lol;&lol;&lol;&lol;&lol;&lol;">'
              '<!ENTITY lol3 "&lol2;&lol2;&lol2;&lol2;&lol2;&lol2;&lol2;&lol2;&lol2;&lol2;">]>\n'
              '<registry><commands>&lol3;</commands></registry>\n')
    external = ('<?xml version="1.0"?>\n<!DOCTYPE r [<!ENTITY x SYSTEM "file:///etc/passwd">]>'
                '<registry>&x;</registry>\n')
    deep = "<registry>" + "<a>" * 80 + "</a>" * 80 + "</registry>\n"
    wide = "<registry>" + "<a/>" * (4 * 1024 * 1024) + "</registry>\n"  # 4 Mi + 1 elements
    for name, text, needle in (("billion laughs", laughs, "ENTITY"),
                               ("external entity", external, "ENTITY"),
                               ("depth bomb", deep, "deeper"),
                               ("element-count bomb", wide, "4 Mi elements"),
                               ("not well-formed", "<registry><a></registry>", "well-formed"),
                               ("not a registry", "<html/>", "registry")):
        ran, toml_out = vk(work, text)
        expect(f"vk.xml refused: {name}", ran.returncode == 1 and needle in ran.stderr
               and not toml_out.exists(), ran.stderr)
    big = work / "big.xml"
    with big.open("wb") as file:
        file.seek(64 * 1024 * 1024)
        file.write(b"\0")
    ran, toml_out = vk(work, source=big)
    expect("vk.xml refused: over 64 MiB", ran.returncode == 1 and "64 MiB" in ran.stderr,
           ran.stderr)
    big.unlink()


def main():
    crux = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    sal_cases(crux, work)
    overlay_refusals(crux, work)
    vk_cases(crux, work)
    if failures:
        print(f"{len(failures)} failure(s): {', '.join(failures)}")
        return 1
    print("bind-c-overlay: all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
