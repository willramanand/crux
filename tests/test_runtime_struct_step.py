"""scripts/benchmark_runtime.py struct_step call-site evidence: the kernel loop must hold exactly one
call to an out-of-line `step` (one xorshift round per call). Canned COFF / ELF disassembly cases plus a
live build: the real kernel passes, a mutant whose `step` lost `noinline` (inlined) fails.
Usage: test_runtime_struct_step.py CRUXC WORK [unittest args]"""
import json
import os
from pathlib import Path
import shutil
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import benchmark_runtime as bench  # noqa: E402

COMPILER = WORK = None

STEP_COFF = """
0000000000000000 <crux_fn_runtime_bench$step>:
       0:      \tsubq\t$0x28, %rsp
       4:      \tincq\t%r8
       7:      \tje\t0x42 <crux_fn_runtime_bench$step+0x42>
       e:      \tmovl\t%edx, %r10d
      11:      \tshll\t$0xd, %r10d
      15:      \txorl\t%edx, %r10d
      1b:      \tshrl\t$0x11, %edx
      24:      \tshll\t$0x5, %r10d
      37:      \tmovl\t%r10d, (%rcx)
      41:      \tretq
      42:      \tleaq\t0x10(%rip), %rcx
      5c:      \tcallq\t0x61 <crux_fn_runtime_bench$step+0x61>
\t\t000000000000005d:  IMAGE_REL_AMD64_REL32\tcrux_panic
      61:      \tint3
"""

KERNEL_COFF = """
0000000000000070 <crux_fn_runtime_bench$kernel>:
      70:      \tpushq\t%rsi
      86:      \tmovl\t$0x5f5e100, %edi
      a0:      \tmovq\t%rax, 0x20(%rsp)
      a5:      \tmovq\t%rsi, %rcx
      a8:      \tcallq\t0xad <crux_fn_runtime_bench$kernel+0x3d>
\t\t00000000000000a9:  IMAGE_REL_AMD64_REL32\tcrux_fn_runtime_bench$step
      ad:      \tmovl\t0x28(%rsp), %edx
      c0:      \tdecl\t%edi
      c2:      \tjne\t0xa0 <crux_fn_runtime_bench$kernel+0x30>
      cc:      \tretq
"""

# ELF, call resolved in-section by the assembler: no relocation, exact `<symbol>` target.
KERNEL_ELF = """
0000000000000070 <crux_fn_runtime_bench$kernel>:
      a0:      \tmovq\t%rax, 0x20(%rsp)
      a8:      \tcallq\t0x0 <crux_fn_runtime_bench$step>
      c0:      \tdecl\t%edi
      c2:      \tjne\t0xa0 <crux_fn_runtime_bench$kernel+0x30>
      cc:      \tretq
"""

C_ELF = """
0000000000000000 <step>:
       0:      \tmovl\t(%rdi), %eax
       8:      \tshll\t$0xd, %eax
      12:      \tshrl\t$0x11, %ecx
      1b:      \tshll\t$0x5, %eax
      25:      \tretq
0000000000000000 <kernel>:
      50:      \tmovl\t%eax, 0x40(%rsp)
      6b:      \tcallq\t0x70 <kernel+0x70>
\t\t000000000000006c:  R_X86_64_PLT32\t.text.step-0x4
      87:      \tdecl\t%ebp
      89:      \tjne\t0x50 <kernel+0x50>
      98:      \tretq
"""


class CannedTests(unittest.TestCase):
    def test_coff_loop_call_passes(self):
        evidence = bench.call_site_evidence(STEP_COFF + KERNEL_COFF, 100_000_000)
        self.assertEqual(evidence["loop"], "a0-c2")
        self.assertEqual(evidence["step_calls_per_run"], 100_000_000)
        self.assertEqual(evidence["loop_instructions"], 6)
        self.assertEqual(evidence["step_hot_path_instructions"], 10)  # entry to first ret, cold panic path excluded
        self.assertEqual(evidence["static_instructions_per_iteration"], 16)

    def test_elf_in_section_call_and_section_relocation(self):
        self.assertEqual(bench.call_site_evidence(STEP_COFF + KERNEL_ELF, 10)["step"], "crux_fn_runtime_bench$step")
        self.assertEqual(bench.call_site_evidence(C_ELF, 10)["loop"], "50-89")

    def test_inlined_step_fails(self):
        inlined = KERNEL_COFF.replace("      ad:      \tmovl\t0x28(%rsp), %edx",
                                      "      ad:      \tshll\t$0xd, %edx").replace("IMAGE_REL_AMD64_REL32\tcrux_fn_runtime_bench$step", "IMAGE_REL_AMD64_REL32\tother")
        with self.assertRaisesRegex(RuntimeError, "kernel shifts"):
            bench.call_site_evidence(inlined, 10)

    def test_call_outside_loop_fails(self):
        hoisted = KERNEL_COFF.replace("      a0:      \tmovq", "      a9:      \tmovq").replace("0xa0 <", "0xa9 <")
        with self.assertRaisesRegex(RuntimeError, "exactly one call"):
            bench.call_site_evidence(STEP_COFF + hoisted, 10)

    def test_two_calls_per_iteration_fail(self):
        doubled = KERNEL_COFF.replace("      ad:      \tmovl\t0x28(%rsp), %edx",
                                      "      ad:      \tcallq\t0x0 <crux_fn_runtime_bench$step>")
        with self.assertRaisesRegex(RuntimeError, "exactly one call"):
            bench.call_site_evidence(STEP_COFF + doubled, 10)

    def test_step_with_loop_or_missing_round_fails(self):
        looped = STEP_COFF.replace("      41:      \tretq", "      41:      \tjne\t0x4 <x>")
        with self.assertRaisesRegex(RuntimeError, "straight-line"):
            bench.call_site_evidence(looped + KERNEL_COFF, 10)
        with self.assertRaisesRegex(RuntimeError, "one out-of-line step"):
            bench.call_site_evidence(KERNEL_COFF, 10)


class LiveTests(unittest.TestCase):
    """Real cruxc -O2 output: the call survives; without `noinline` LLVM inlines it and the check fails."""

    @classmethod
    def setUpClass(cls):
        cache = bench.cache_values(COMPILER.parent)
        cls.env = dict(os.environ)
        for variable in ("INCLUDE", "LIB"):
            if cache.get("CRUX_HOST_" + variable):
                cls.env[variable] = cache["CRUX_HOST_" + variable]
        clang = Path(cache["CRUX_CLANG"])
        cls.objdump = clang.with_name("llvm-objdump.exe" if os.name == "nt" else "llvm-objdump-23")
        shutil.rmtree(WORK, ignore_errors=True)
        WORK.mkdir(parents=True)

    def assembly(self, name, text):
        folder = WORK / name
        folder.mkdir()
        source, binary = folder / "main.crn", folder / ("program.exe" if os.name == "nt" else "program")
        source.write_text(text, encoding="utf-8")
        bench.execute([COMPILER, "build", source, "-o", binary, "--release", "--format", "json"], WORK, self.env)
        bench.execute([binary], WORK, self.env)  # output oracle: the run did all the rounds
        metadata = next(path for path in (WORK / ".crux/compiler/cache").glob("*/metadata.json")
                        if json.loads(path.read_text())["output"] == str(binary))
        # --release: per-module CGUs (D-P2.30); cgus[0] = unit 0, whose store object holds the kernel.
        key = json.loads(metadata.read_text())["cgus"][0]["key"]
        bench.retained_kernel(self.objdump, metadata.parent.parent.parent / "objects" / (key + ".o"), folder, self.env)
        return (folder / "assembly.txt").read_text(encoding="utf-8")

    def test_kernel_calls_step_and_inlined_mutant_fails(self):
        texts, _ = bench.aggregate_sources("struct_step", 1000)
        evidence = bench.call_site_evidence(self.assembly("real", texts["crux"]), 1000)
        self.assertEqual(evidence["step_calls_per_iteration"], 1)
        mutant = texts["crux"].replace("noinline fn step", "fn step")
        self.assertNotEqual(mutant, texts["crux"])
        with self.assertRaisesRegex(RuntimeError, "kernel shifts"):
            bench.call_site_evidence(self.assembly("inlined", mutant), 1000)


if __name__ == "__main__":
    COMPILER, WORK = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
