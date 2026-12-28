#!/usr/bin/env python3
"""Exercise benchmark adapters and CLI validation without running a benchmark."""
import contextlib
import io
from pathlib import Path
import random
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))
import workloads


class BenchmarkAdapters(unittest.TestCase):
    root = Path("/fixture/test tree")

    def test_byte_summaries(self):
        for output in (b"  4096 b /fixture/test tree\n", b" 4096B\ttest tree\r\n",
                       b"    4096 test tree\n", b"4096\t/fixture/test tree"):
            with self.subTest(output=output):
                self.assertEqual(workloads.competitor_bytes(output, self.root), 4096)

    def test_reject_nonbyte_or_unrelated_rows(self):
        for output in (b"", b"4 KiB test tree", b"4.0 B test tree", b"-1 test tree",
                       b"4096 /else/test tree", b"4096 test tree (1 error)", b"4096 /fixture/test",
                       b"4096 b test tree\n4096 b total\n", b"4096 /fixture/test tree\n\n"):
            with self.subTest(output=output):
                self.assertIsNone(workloads.competitor_bytes(output, self.root))

    def test_dua_second_operand_must_be_empty(self):
        row = b"4096 b /fixture/test tree"
        self.assertEqual(workloads.competitor_bytes(row+b"\n 0 b /dev/null", self.root, "dua"), 4096)
        for unexpected in (b"4096 b /dev/null", b"0 b /other", row):
            self.assertIsNone(workloads.competitor_bytes(row+b"\n"+unexpected, self.root, "dua"))

    def test_explicit_tools_and_raw_flags(self):
        def fake(cmd):
            if cmd[1] == "--version":
                return 0, b"test version"
            return 1, b"0 b /dev/null\n4096 b /fixture/test tree" if cmd[0] == "dua" else b"4096 test tree"

        with patch.object(workloads.shutil, "which", side_effect=lambda name: name), \
                patch.object(workloads, "run", side_effect=fake):
            commands, _ = workloads.optional_tools(["dua", "gdu"], self.root, required=True)
        self.assertEqual(commands["dua"], ["dua", "--format", "bytes", "aggregate", "--no-total", self.root, "/dev/null"])
        self.assertEqual(commands["gdu"], ["gdu", "-n", "-c", "-p", "-s", "--no-prefix", self.root])

    def test_unsupported_tools_fail_only_when_required(self):
        for result, reason in [(b"1 KiB test tree", "unsupported byte summary"),
                               (b"gdu (GNU coreutils)", "GNU du alias"),
                               (subprocess.CalledProcessError(1, "gdu"), "unsupported options")]:
            with self.subTest(reason=reason), patch.object(workloads.shutil, "which", return_value="gdu"), \
                    patch.object(workloads, "run") as mock:
                if isinstance(result, bytes):
                    mock.return_value = 1, result
                else:
                    mock.side_effect = result
                workloads.optional_tools(["gdu"], self.root)
                with self.assertRaisesRegex(ValueError, reason):
                    workloads.optional_tools(["gdu"], self.root, required=True)

    def test_cli_rejects_missing_or_implicit_tools_before_trial(self):
        with tempfile.TemporaryDirectory() as directory:
            for tools, message in [("none", "explicit"), ("auto", "explicit"), ("unknown", "unknown"),
                                   ("dua,gdu", "dua (unavailable), gdu (unavailable)")]:
                args = ["workloads.py", "--require-tools", "--tools", tools, "--tmpdir", directory]
                err = io.StringIO()
                with self.subTest(tools=tools), patch.object(sys, "argv", args), \
                        patch.object(workloads.shutil, "which", side_effect=lambda n: "du" if n == "du" else None), \
                        patch.object(workloads, "run", return_value=(1, b"du (GNU coreutils)")), \
                        patch.object(workloads, "trial") as trial, contextlib.redirect_stderr(err), \
                        self.assertRaises(SystemExit) as caught:
                    workloads.main()
                self.assertEqual(caught.exception.code, 2)
                self.assertIn(message, err.getvalue())
                trial.assert_not_called()
                self.assertEqual(list(Path(directory).iterdir()), [])

    def test_accounting_mismatch_never_receives_a_ratio(self):
        args = SimpleNamespace(tools=["dua"], du="du", samples=2, require_tools=True, cold_hook=None)
        # First measured result differs. A matching second round must not erase it.
        values = iter([4096, 4096, 1024, 4096])

        def fake(cmd):
            if cmd[1] == "--version":
                return 1, b"test version"
            if cmd[0] == "dua":
                return 1, f"{next(values)} b test tree".encode()
            return 1, b"4096\t/fixture/test tree"

        with patch.object(workloads.shutil, "which", return_value="dua"), \
                patch.object(workloads, "run", side_effect=fake):
            warm = workloads.scenario(args, random.Random(1), self.root, ["flashdu"], "root")["warm"]
        self.assertIn("dua", warm["latency"])
        self.assertNotIn("dua", warm["median_speedup"])
        self.assertEqual(warm["optional_baselines"]["dua"]["comparison"], "different accounting")


if __name__ == "__main__":
    unittest.main(verbosity=2)
