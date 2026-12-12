"""L4 `@build::embed` / `@build::embed_text` (core-ergonomics.md section 4, D641, D642, D-C231).

Usage: test_embed.py CRUXC CRUX WORK_DIR

Accepts bytes, text and nested paths (and `..` that stays inside the package); refuses each
package-escape / bad-input class at the trust boundary with its own code (E0890 refused path,
E0891 missing / not a regular file, E0892 over the size bound, E0894 invalid UTF-8 for text); an
edit to an embedded file rebuilds (no stale no-op or CGU hit) while an unchanged rebuild is a
no-op. Project builds (crux.toml, `crux run`) bind each package, dependencies included, to its
own root.
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import unittest

COMPILER = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None
TOOL = pathlib.Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
WORK = pathlib.Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None
EXE = ".exe" if os.name == "nt" else ""


def program(body):
    return "module app;\n\nfn main(): i32 {\n" + body + "\n}\n"


class Embed(unittest.TestCase):
    def package(self, name, files):
        """A fresh tree WORK/name/pkg holding `files` (str -> text, bytes -> bytes); returns its
        main.cx. WORK/name/outside.txt sits just outside the tree for escape attempts."""
        top = WORK / name
        shutil.rmtree(top, ignore_errors=True)
        root = top / "pkg"
        root.mkdir(parents=True)
        (top / "outside.txt").write_text("secret", encoding="utf-8")
        for path, content in files.items():
            target = root / path
            target.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, bytes):
                target.write_bytes(content)
            else:
                target.write_text(content, encoding="utf-8", newline="\n")
        return root / "main.cx"

    def cruxc(self, *args, cwd=None, env=None):
        return subprocess.run([str(COMPILER), *map(str, args)], capture_output=True, text=True,
                              encoding="utf-8", timeout=120, cwd=cwd, env=env)

    def run_exit(self, main):
        result = self.cruxc("run", main, cwd=main.parent)
        self.assertNotIn("error", result.stderr, result.stderr)
        return result.returncode

    def codes(self, main, env=None):
        result = self.cruxc("check", main, "--format", "json", cwd=main.parent, env=env)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        report = json.loads(result.stdout)
        return [d["code"] for d in report.get("diagnostics", [])], result.stdout

    def refuse(self, name, call, code, why, files=None, env=None):
        main = self.package(name, {"main.cx": program("    let v = " + call + ";\n    return 0;"),
                                   "ok.txt": "ok", **(files or {})})
        codes, text = self.codes(main, env)
        self.assertIn(code, codes, text)
        self.assertIn(why, text)  # each guard's own message: RED without that guard
        return main

    # Accept.
    def test_bytes_text_nested(self):
        main = self.package("accept", {
            "main.cx": "module app;\n\n"
                       "fn total(bytes: Slice<u8>): i32 {\n    return bytes.len() as i32;\n}\n\n"
                       "fn main(): i32 {\n"
                       "    let bytes = @build::embed(\"assets/deep/blob.bin\");\n"
                       "    let checked = total(@build::embed(\"assets/deep/blob.bin\"));\n"
                       "    let text = @build::embed_text(\"./help.txt\");\n"
                       "    return checked * 10 + (bytes[2] as i32) + (text.byte_len() as i32) * 50;\n}\n",
            "assets/deep/blob.bin": bytes([0, 255, 7, 13]),
            "help.txt": "h\u00e9!"})  # 4 UTF-8 bytes
        self.assertEqual(self.run_exit(main), 4 * 50 + 4 * 10 + 7)  # < 256: POSIX status = 1 byte

    def test_imported_module_relative_to_its_file(self):
        main = self.package("imported", {
            "main.cx": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                       "    return assets::size();\n}\n",
            "lib/assets.cx": "module lib::assets;\n\npub fn size(): i32 {\n"
                             "    return @build::embed(\"blob.bin\").len() as i32;\n}\n",
            "lib/blob.bin": b"12345678"})
        self.assertEqual(self.run_exit(main), 8)
        escape = self.package("imported_escape", {
            "main.cx": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                       "    return assets::size();\n}\n",
            "lib/assets.cx": "module lib::assets;\n\npub fn size(): i32 {\n"
                             "    return @build::embed(\"../../outside.txt\").len() as i32;\n}\n"})
        codes, text = self.codes(escape)
        self.assertIn("E0890", codes, text)

    def test_empty_file(self):
        main = self.package("empty", {"main.cx": program(
            "    return @build::embed(\"e.bin\").len() as i32 + 3;"), "e.bin": b""})
        self.assertEqual(self.run_exit(main), 3)

    # Refusals, one per guard.
    def test_dotdot_inside_accepted(self):
        # `..` is fine while the canonical target stays inside the root (the `src/` + `assets/` layout).
        main = self.package("dotdot_in", {
            "main.cx": "module app;\n\nimport lib::assets;\n\nfn main(): i32 {\n"
                       "    return @build::embed(\"sub/../ok.txt\").len() as i32 * 10 + assets::size();\n}\n",
            "lib/assets.cx": "module lib::assets;\n\npub fn size(): i32 {\n"
                             "    return @build::embed(\"../data/x.bin\").len() as i32;\n}\n",
            "data/x.bin": b"12345", "sub/x": "x", "ok.txt": "ab"})
        self.assertEqual(self.run_exit(main), 2 * 10 + 5)

    def test_dotdot_escape(self):
        self.refuse("dotdot", '@build::embed("../outside.txt")', "E0890", "outside the package root")
        self.refuse("dotdot2", '@build::embed("sub/../../outside.txt")', "E0890", "outside the package root",
                    {"sub/x": "x"})
        # An escape stays E0890 when the target is missing: no probing outside the root.
        self.refuse("dotdot3", '@build::embed("../nope.txt")', "E0890", "outside the package root")

    def test_absolute(self):
        outside = str((WORK / "absolute" / "outside.txt").as_posix())
        # Windows refuses the drive colon first; POSIX refuses the leading '/'.
        why = "':' (drive" if os.name == "nt" else "absolute path"
        self.refuse("absolute", '@build::embed("' + outside + '")', "E0890", why)
        self.refuse("rooted", '@build::embed("/etc/passwd")', "E0890", "absolute path")

    def test_backslash_and_unc(self):
        self.refuse("backslash", '@build::embed("sub\\\\ok.txt")', "E0890", "use '/' separators")
        self.refuse("unc", '@build::embed("\\\\\\\\?\\\\C:\\\\x")', "E0890", "use '/' separators")
        self.refuse("stream", '@build::embed("ok.txt:secret")', "E0890", "':' (drive")
        self.refuse("control", '@build::embed("ok\\t.txt")', "E0890", "control character")

    def test_device_names(self):
        for name in ("NUL", "con.txt", "COM1", "lpt9.bin", "AUX", "CONIN$", "sub/prn"):
            with self.subTest(name=name):
                self.refuse("device", '@build::embed("' + name + '")', "E0890", "reserved device name")

    def test_trailing_dot_and_empty_component(self):
        self.refuse("dot", '@build::embed("ok.txt.")', "E0890", "ends with '.' or a space")
        self.refuse("space", '@build::embed("ok.txt ")', "E0890", "ends with '.' or a space")
        self.refuse("double", '@build::embed("sub//ok.txt")', "E0890", "empty path component")
        self.refuse("empty", '@build::embed("")', "E0890", "the path is empty")

    def test_symlink_escape(self):
        main = self.package("symlink", {"main.cx": program(
            '    let v = @build::embed("link.txt");\n    return 0;')})
        try:
            os.symlink(main.parent.parent / "outside.txt", main.parent / "link.txt")
        except (OSError, NotImplementedError) as error:
            self.skipTest(f"symlink creation not permitted on this host: {error}")
        codes, text = self.codes(main)
        self.assertIn("E0890", codes, text)
        self.assertIn("outside the package root", text)

    def test_symlink_inside_accepted(self):
        main = self.package("symlink_in", {"main.cx": program(
            '    return @build::embed("link.txt").len() as i32;'), "real.txt": "abcd"})
        try:
            os.symlink(main.parent / "real.txt", main.parent / "link.txt")
        except (OSError, NotImplementedError) as error:
            self.skipTest(f"symlink creation not permitted on this host: {error}")
        self.assertEqual(self.run_exit(main), 4)

    @unittest.skipUnless(os.name == "nt", "directory junctions are Windows-only")
    def test_junction_escape(self):
        main = self.package("junction", {"main.cx": program(
            '    let v = @build::embed("j/outside.txt");\n    return 0;')})
        made = subprocess.run(["cmd", "/c", "mklink", "/J", str(main.parent / "j"),
                               str(main.parent.parent)], capture_output=True, text=True)
        self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        codes, text = self.codes(main)
        self.assertIn("E0890", codes, text)
        self.assertIn("outside the package root", text)

    def test_hard_link_refused(self):
        # HX1.7 (L1348, D-C331): a hard link inside the package naming a file outside has a
        # canonical path inside; a second name is refused whatever it points at.
        main = self.package("hardlink", {"main.cx": program(
            '    let v = @build::embed("hl.txt");\n    return 0;')})
        try:
            os.link(main.parent.parent / "outside.txt", main.parent / "hl.txt")
        except OSError as error:
            self.skipTest(f"hard link creation not permitted on this host: {error}")
        codes, text = self.codes(main)
        self.assertIn("E0890", codes, text)
        self.assertIn("more than one name (hard link)", text)

    def test_link_swapped_in_after_the_check_refused(self):
        # HX1.7 (L1346): the race replayed through the CRUX_INTERNAL_EMBED_RACE seam: `d` passes
        # the canonical-path check, then a junction / symlink to a directory outside takes its
        # name before the read. The opened handle's final path is outside: refused.
        main = self.package("race", {"main.cx": program(
            '    let v = @build::embed("d/data.txt");\n    return 0;'), "d/data.txt": "inside"})
        outside = main.parent.parent / "out"
        outside.mkdir()
        (outside / "data.txt").write_text("secret", encoding="utf-8")
        swap = main.parent / "swap"
        if os.name == "nt":
            made = subprocess.run(["cmd", "/c", "mklink", "/J", str(swap), str(outside)],
                                  capture_output=True, text=True)
            self.assertEqual(made.returncode, 0, made.stdout + made.stderr)
        else:
            os.symlink(outside, swap)
        env = dict(os.environ, CRUX_INTERNAL_EMBED_RACE=str(main.parent / "d") + "|" + str(swap))
        codes, text = self.codes(main, env)
        self.assertIn("E0890", codes, text)
        self.assertIn("a link swapped in after the check", text)

    def test_directory(self):
        self.refuse("directory", '@build::embed("sub")', "E0891", "is not a regular file", {"sub/x.txt": "x"})

    def test_missing(self):
        self.refuse("missing", '@build::embed("nope.bin")', "E0891", "cannot find file")

    def test_over_size(self):
        env = dict(os.environ, CRUX_INTERNAL_EMBED_LIMIT="4")
        self.refuse("size", '@build::embed("big.bin")', "E0892", "exceeds the embed limit", {"big.bin": b"12345"}, env)
        main = self.package("size_ok", {"main.cx": program(
            '    return @build::embed("four.bin").len() as i32;'), "four.bin": b"1234"})
        result = self.cruxc("run", main, cwd=main.parent, env=env)
        self.assertEqual(result.returncode, 4, result.stderr)

    def test_invalid_utf8_text(self):
        self.refuse("utf8", '@build::embed_text("bad.txt")', "E0894", "is not valid UTF-8", {"bad.txt": b"ok\xff"})
        main = self.package("utf8_bytes", {"main.cx": program(
            '    return @build::embed("bad.bin").len() as i32;'), "bad.bin": b"ok\xff"})
        self.assertEqual(self.run_exit(main), 3)

    def test_bad_forms(self):
        self.refuse("unknown", '@build::embedd("ok.txt")', "E0801", "unknown built-in")
        self.refuse("not_literal", '@build::embed(1)', "E0802", "takes one string literal")
        self.refuse("align", '@build::embed("ok.txt", align = 16)', "E0901",
                    "@build::embed does not support options such as `align = N`")

    def test_declaration_position(self):
        main = self.package("declaration", {"main.cx":
            "module app;\n\n@build::embed(\"ok.txt\")\nfn main(): i32 {\n    return 0;\n}\n",
            "ok.txt": "ok"})
        codes, text = self.codes(main)
        self.assertIn("E0801", codes, text)
        self.assertIn("is an expression", text)

    def test_inactive_target_not_read(self):
        # A declaration for another target is dropped before any embed file is read.
        other = "linux" if os.name == "nt" else "windows"
        main = self.package("inactive", {"main.cx":
            "module app;\n\n@target::os(\"" + other + "\")\nfn other(): i32 {\n"
            "    return @build::embed(\"missing.bin\").len() as i32;\n}\n\n"
            "fn main(): i32 {\n    return 5;\n}\n"})
        self.assertEqual(self.run_exit(main), 5)

    # Cache: an edit rebuilds; no edit is a no-op.
    def test_edit_rebuilds(self):
        main = self.package("cache", {"main.cx": program(
            '    return @build::embed("data.bin").len() as i32;'), "data.bin": b"abc"})
        output = main.parent / ("out" + EXE)
        timing = main.parent / "timings.json"

        def build():
            result = self.cruxc("build", main, "-o", output, "--timings", timing, cwd=main.parent)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return json.loads(timing.read_text())

        def run():
            return subprocess.run([str(output)], timeout=30).returncode

        self.assertFalse(build()["cache_hit"])
        self.assertEqual(run(), 3)
        self.assertTrue(build()["cache_hit"])  # unchanged: the no-op fast path
        (main.parent / "data.bin").write_bytes(b"abcdefg")
        again = build()
        self.assertFalse(again["cache_hit"])
        self.assertEqual(again["counters"]["cgus_reused"], 0)  # the unit's CGU key changed
        self.assertEqual(run(), 7)
        # Same size, new bytes, mtime restored: content decides, not mtimes.
        stat = (main.parent / "data.bin").stat()
        (main.parent / "data.bin").write_bytes(b"ABCDEFG")
        os.utime(main.parent / "data.bin", ns=(stat.st_atime_ns, stat.st_mtime_ns))
        self.assertFalse(build()["cache_hit"])
        self.assertTrue(build()["cache_hit"])

    # Project builds: the bound is the package root (crux.toml directory), per package.
    def tool(self, *args):
        return subprocess.run([str(TOOL), *map(str, args), "--offline"], capture_output=True, text=True,
                              encoding="utf-8", timeout=180)

    def project(self, name, main_body, files=None, library=None):
        """WORK/name/app (crux.toml + src/main.cx + `files`), plus WORK/name/lib when `library`
        is {"src/lib.cx": text, ...}; returns (app manifest, lib root or None)."""
        top = WORK / name
        shutil.rmtree(top, ignore_errors=True)
        app = top / "app"
        (app / "src").mkdir(parents=True)
        (app / "crux.toml").write_text("[package]\nname = 'app'\nversion = '0.1.0'\nentry = 'src/main.cx'\n")
        (app / "src" / "main.cx").write_text(
            "module main;\n\n" + ("import lib;\n\n" if library else "") + "fn main(): i32 {\n" +
            main_body + "\n}\n")
        (top / "outside.txt").write_text("secret")
        for path, content in (files or {}).items():
            (app / path).parent.mkdir(parents=True, exist_ok=True)
            (app / path).write_bytes(content)
        lib = None
        if library:
            lib = top / "lib"
            (lib / "src").mkdir(parents=True)
            (lib / "crux.toml").write_text(
                "[package]\nname = 'lib'\nversion = '0.1.0'\nentry = 'src/lib.cx'\n")
            for path, content in library.items():
                (lib / path).parent.mkdir(parents=True, exist_ok=True)
                (lib / path).write_bytes(content) if isinstance(content, bytes) else \
                    (lib / path).write_text(content, newline="\n")
            added = self.tool("add", "lib", "--path", lib, "--manifest-path", app / "crux.toml")
            self.assertEqual(added.returncode, 0, added.stdout + added.stderr)
        return app / "crux.toml", lib

    def test_project_package_root(self):
        manifest, _ = self.project("proj", "    return @build::embed(\"../assets/x.bin\").len() as i32;",
                                   {"assets/x.bin": b"abc"})
        self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 3)
        self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 3)  # no-op
        (manifest.parent / "assets" / "x.bin").write_bytes(b"abcdefg")
        self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 7)  # edit rebuilds
        # Past the package root (crux.toml's directory): refused, existing or missing target.
        for target in ("../../outside.txt", "../../nope.txt"):
            with self.subTest(target=target):
                main = manifest.parent / "src" / "main.cx"
                main.write_text("module main;\n\nfn main(): i32 {\n    return @build::embed(\"" + target +
                                "\").len() as i32;\n}\n")
                result = self.tool("check", "--manifest-path", manifest)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("E0890", result.stdout + result.stderr)

    def test_project_dependency_bound_to_its_own_root(self):
        library = {"src/lib.cx": "module lib;\n\npub fn size(): i32 {\n"
                                 "    return @build::embed(\"../assets/d.bin\").len() as i32;\n}\n",
                   "assets/d.bin": b"1234"}
        manifest, lib = self.project("dep_ok", "    return lib::size();", library=library)
        self.assertEqual(self.tool("run", "--manifest-path", manifest).returncode, 4)
        # `..` out of the dependency into the root package: refused, existing target.
        escapes = {"dotdot": "../../app/shared.txt"}
        # A symlink inside the dependency that lands inside the root package: refused too.
        for name, target in escapes.items():
            with self.subTest(name=name):
                manifest, lib = self.project("dep_" + name, "    return lib::size();", {"shared.txt": b"s"},
                                             {"src/lib.cx": library["src/lib.cx"].replace("../assets/d.bin", target)})
                result = self.tool("check", "--manifest-path", manifest)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("E0890", result.stdout + result.stderr)
        manifest, lib = self.project("dep_symlink", "    return lib::size();", {"shared.txt": b"s"},
                                     {"src/lib.cx": library["src/lib.cx"].replace("../assets/d.bin", "link.txt")})
        try:
            os.symlink(manifest.parent / "shared.txt", lib / "src" / "link.txt")
        except (OSError, NotImplementedError) as error:
            self.skipTest(f"symlink creation not permitted on this host: {error}")
        result = self.tool("check", "--manifest-path", manifest)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("E0890", result.stdout + result.stderr)
        self.assertIn("outside the package root", result.stdout + result.stderr)


if __name__ == "__main__":
    if COMPILER is None or TOOL is None or WORK is None:
        print(__doc__)
        sys.exit(2)
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    unittest.main(argv=[sys.argv[0], *sys.argv[4:]], verbosity=1)
