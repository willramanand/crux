"""scripts/lsp_bench.py: pure helpers (percentiles, positions, identifier picks, mid-DAG choice) and
smoke runs against a real `crux lsp` on the std and 10k cases (schema, counters, no errors).
Usage: test_lsp_bench.py <crux> <work dir> [unittest args]"""
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import lsp_bench as bench  # noqa: E402

CRUX = Path(sys.argv[1]).resolve()
WORK = Path(sys.argv[2]).resolve()
WORK.mkdir(parents=True, exist_ok=True)
sys.argv[1:] = sys.argv[3:]
METRICS = {"cold_first_diagnostics", "hover", "definition", "document_symbol", "formatting", "edit_diagnostics"}


class Helpers(unittest.TestCase):
    def test_percentile_is_nearest_rank(self):
        samples = list(range(1, 101))
        self.assertEqual(bench.percentile(samples, 0.5), 50)
        self.assertEqual(bench.percentile(samples, 0.95), 95)
        self.assertEqual(bench.percentile([7.0], 0.95), 7.0)
        self.assertEqual(bench.percentile([3, 1, 2], 0.5), 2)
        self.assertEqual(bench.percentile([1, 2, 3, 4], 0.95), 4)

    def test_summary(self):
        self.assertEqual(bench.summary([]), {"n": 0})
        result = bench.summary([2.0, 1.0, 3.0])
        self.assertEqual((result["n"], result["p50"], result["p95"], result["max"]), (3, 2.0, 3.0, 3.0))
        self.assertEqual(result["samples"], [2.0, 1.0, 3.0])

    def test_positions_count_utf16_units(self):
        text = "ab\n\U0001F600x\ny"
        self.assertEqual(bench.lsp_position(text, 0), {"line": 0, "character": 0})
        self.assertEqual(bench.lsp_position(text, text.index("x")), {"line": 1, "character": 2})
        self.assertEqual(bench.lsp_position(text, len(text)), {"line": 2, "character": 1})

    def test_identifier_offsets_skip_keywords_and_comments(self):
        text = "module m;\n// hidden words here\nfn alpha(beta: i32): i32 {\n    return beta;\n}\n"
        def word(offset):
            start = end = offset
            while start > 0 and (text[start - 1].isalnum() or text[start - 1] == "_"):
                start -= 1
            while end < len(text) and (text[end].isalnum() or text[end] == "_"):
                end += 1
            return text[start:end]
        picked = [word(offset) for offset in bench.identifier_offsets(text, 100)]
        self.assertEqual(picked, ["m", "alpha", "beta", "i32", "i32", "beta"])
        many = "x " * 1000
        spread = bench.identifier_offsets(many, 10)
        self.assertEqual(len(spread), 10)
        self.assertEqual(spread, bench.identifier_offsets(many, 10))
        self.assertGreater(spread[-1], len(many) * 0.8)

    def test_mid_dag_module(self):
        modules = {"unit0": [], "unit1": ["unit0"], "unit2": ["unit1"], "unit3": ["unit2", "unit0"],
                   "unit4": ["unit3"], "unit5": ["unit1"]}
        self.assertEqual(bench.import_heights(modules),
                         {"unit0": 0, "unit1": 1, "unit2": 2, "unit3": 3, "unit4": 4, "unit5": 2})
        self.assertEqual(bench.mid_dag_module(modules), "unit2")
        with self.assertRaises(ValueError):
            bench.import_heights({"a": ["b"], "b": ["a"]})

    def test_body_line(self):
        self.assertEqual(bench.body_line("fn f(): i32 {\n    return 1;\n}\n"), 1)
        with self.assertRaises(ValueError):
            bench.body_line("module m;\n")


class Smoke(unittest.TestCase):
    def run_bench(self, case, samples=3, edits=2):
        out = Path(tempfile.mkdtemp(dir=WORK)) / "bench.json"
        code = bench.main(["--crux", str(CRUX), "--cases", case, "--work", str(WORK), "--samples", str(samples),
                           "--edits", str(edits), "--starts", "1", "--build", "test", "--out", str(out)])
        self.assertEqual(code, 0)
        report = json.loads(out.read_text(encoding="utf-8"))
        self.assertEqual(report["schema"], bench.SCHEMA)
        self.assertEqual(len(report["cases"]), 1)
        result = report["cases"][0]
        self.assertEqual(set(result["metrics"]), METRICS)
        self.assertEqual(result["first_errors"], 0)
        stats = result["stats"]
        self.assertEqual(stats["full_analyses"], 1 + edits, "one analysis per open + per edit")
        self.assertEqual(stats["position_indexes"], 1)
        for method in ("hover", "definition", "documentSymbol", "formatting"):
            self.assertEqual(stats["requests"][f"textDocument/{method}"], len(result["metrics"]["hover"]["samples"])
                             if method in ("hover", "definition") else samples)
        self.assertEqual(result["metrics"]["edit_diagnostics"]["n"], edits)
        return result

    def test_std_case(self):
        result = self.run_bench("std")
        self.assertEqual(result["active"], "main.cx")
        self.assertEqual(result["metrics"]["hover"]["n"], 3)

    def test_generated_10k_case_opens_mid_dag_module_without_errors(self):
        result = self.run_bench("10k", samples=2, edits=2)
        self.assertRegex(result["active"], r"^unit\d+\.cx$")
        self.assertGreater(result["active_lines"], 100)


if __name__ == "__main__":
    unittest.main(verbosity=2)
