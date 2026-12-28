#!/usr/bin/env python3
"""Exercise Flashdu metrics, safe textfile publication and monitoring assets."""
from contextlib import closing
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import stat
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("FLASHDU", ROOT / "flashdu")).resolve()
ASSETS = ROOT / "integrations" / "observability"
SCRIPT = ASSETS / "flashdu-textfile"
RULES = ASSETS / "flashdu.rules.yml"


def invoke(*args, ok=True):
    result = subprocess.run(args, capture_output=True, timeout=30)
    if (ok and result.returncode != 0) or (not ok and result.returncode <= 0):
        raise AssertionError((result.returncode, result.stdout, result.stderr))
    return result.stdout.decode()


def gauges(text):
    return {key: float(number) for key, number in re.findall(
        r"^flashdu_(\w+) ([-0-9.eE+]+)$", text, re.M)}


class Observability(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="flashdu-observe-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.directory = self.base / "collector"
        self.directory.mkdir(mode=0o750)
        self.output = self.directory / "flashdu.prom"
        self.db = self.base / "usage.db"
        self.root = self.base / "data"
        self.child = self.root / 'a "quoted" path\\with\nnewline'
        self.child.mkdir(parents=True)
        (self.child / "bytes").write_bytes(b"data" * 1025)
        self.cli = [BINARY, "--db", self.db]
        self.exporter = [SCRIPT, "--binary", BINARY, "--db", self.db, "--directory", self.directory]

    def test_atomic_export_with_real_writer(self):
        watcher = subprocess.Popen([*self.cli, "watch", self.root, "--rescan-sec", "0"])
        try:
            deadline = time.monotonic() + 5
            while True:
                self.assertIsNone(watcher.poll())
                result = subprocess.run([*self.cli, "status", "--json"], capture_output=True, timeout=5)
                if not result.returncode and json.loads(result.stdout)["state"] == "ready":
                    break
                self.assertLess(time.monotonic(), deadline, result)
                time.sleep(.03)
            invoke(*self.exporter)
            first = self.output.read_text()
            self.assertEqual(gauges(first)["ready"], 1)
            self.assertNotIn(str(self.base), first)
            self.assertNotIn("flashdu_directory_bytes", first)
            self.assertEqual(stat.S_IMODE(self.output.stat().st_mode), 0o640)
            self.assertEqual(self.output.stat().st_gid, self.directory.stat().st_gid)
        finally:
            watcher.terminate()
            try:
                watcher.wait(timeout=5)
            except subprocess.TimeoutExpired:
                watcher.kill()
                watcher.wait()
                self.fail("watcher did not stop")
        self.assertEqual(watcher.returncode, 0)
        with self.output.open() as previous:
            invoke(*self.exporter, "--path", self.child, "--path", self.child, "--since", "1h")
            self.assertNotEqual(os.fstat(previous.fileno()).st_ino, self.output.stat().st_ino)
            self.assertEqual(previous.read(), first)
        stopped = self.output.read_text()
        self.assertEqual(gauges(stopped)["ready"], 0)
        self.assertNotIn("flashdu_time_to_full_seconds", stopped)
        label = "flashdu_directory_bytes{path=" + json.dumps(str(self.child), ensure_ascii=False) + "} "
        self.assertEqual(stopped.count(label), 1)
        row, = json.loads(invoke(*self.cli, "-s", "--json", self.child))
        self.assertIn(label + str(row["allocated"]) + "\n", stopped)
        self.assertEqual(list(self.directory.iterdir()), [self.output])

    def test_bad_inputs_preserve_last_good_file(self):
        invoke(*self.cli, "scan", self.root)
        invoke(*self.exporter)
        previous = self.output.read_bytes()
        invoke(*self.cli, "metrics", "--json", ok=False)
        invoke(*self.cli, "metrics", "--require-live", ok=False)
        for bad in (["--path", self.base], ["--path", self.root / "missing"],
                    ["--path", self.child / "bytes"], ["--binary", "/usr/bin/true"]):
            invoke(*self.exporter, *bad, ok=False)
            self.assertEqual(self.output.read_bytes(), previous)
            self.assertEqual(list(self.directory.iterdir()), [self.output])
        self.directory.chmod(0o770)
        invoke(*self.exporter, ok=False)
        self.directory.chmod(0o750)
        self.db.chmod(0o644)
        invoke(*self.exporter, ok=False)
        self.db.chmod(0o600)
        alias = self.base / "link"
        alias.symlink_to(self.directory)
        invoke(*self.exporter, "--directory", alias, ok=False)
        self.assertEqual(self.output.read_bytes(), previous)
        target = self.base / "protected"
        target.write_bytes(b"unchanged")
        self.output.unlink()
        self.output.symlink_to(target)
        invoke(*self.exporter, ok=False)
        self.assertTrue(self.output.is_symlink())
        self.assertEqual(target.read_bytes(), b"unchanged")

    def test_forecast_metric_contract(self):
        # Retain a genuine live writer while exercising a synthetic series.
        watcher = subprocess.Popen([*self.cli, "watch", self.root, "--rescan-sec", "0"])
        self.addCleanup(watcher.wait, timeout=5)
        self.addCleanup(watcher.terminate)
        deadline = time.monotonic() + 10
        while subprocess.run([*self.cli, "status"], capture_output=True).returncode:
            self.assertIsNone(watcher.poll())
            self.assertLess(time.monotonic(), deadline)
            time.sleep(.02)
        now = time.time_ns() // 1_000_000
        with closing(sqlite3.connect(self.db)) as db:
            db.execute("DELETE FROM tl_space")
            for i in range(3):
                db.execute("INSERT INTO tl_space VALUES(?,?,?,?,?,?,?,?)",
                           (now - (2-i)*60000, 1, 1, 1, 200000, 120000-i*6000, 10000-i*420, 1))
            db.commit()
        report = gauges(invoke(*self.cli, "metrics", "--since", "24h"))
        self.assertEqual(report["time_to_full_seconds"], 1080)
        self.assertEqual(report["growth_bytes_per_second"], -7)
        self.assertEqual(report["consumption_bytes_per_second"], 100)
        self.assertNotIn("time_to_full_seconds", gauges(invoke(*self.cli, "metrics", "--since", "1m")))

    def test_dashboard_and_rule_contracts(self):
        board = json.loads((ASSETS / "grafana.json").read_text())
        variables = {v["name"]: v for v in board["templating"]["list"]}
        self.assertEqual(variables["DS_PROMETHEUS"]["query"], "prometheus")
        self.assertTrue({"job", "instance", "directory"}.issubset(variables))
        ids, cells, expressions = set(), set(), []
        for panel in board["panels"]:
            self.assertNotIn(panel["id"], ids)
            ids.add(panel["id"])
            self.assertEqual(panel["datasource"]["uid"], "${DS_PROMETHEUS}")
            grid = panel["gridPos"]
            for x in range(grid["x"], grid["x"] + grid["w"]):
                self.assertIn(x, range(24))
                for y in range(grid["y"], grid["y"] + grid["h"]):
                    self.assertNotIn((x, y), cells)
                    cells.add((x, y))
            for target in panel["targets"]:
                self.assertIn("$instance", target["expr"])
                self.assertIn("$job", target["expr"])
                expressions.append(target["expr"])
        rules = RULES.read_text()
        source = (ROOT / "src" / "observe.cpp").read_text()
        known = {"flashdu_" + key for key in re.findall(r'metric\("(\w+)"', source)}
        known.update({"flashdu_directory_bytes", "flashdu_enabled"})
        combined = "\n".join(expressions)
        self.assertTrue({"flashdu_directory_bytes", "flashdu_heartbeat_timestamp_seconds",
                         "flashdu_export_timestamp_seconds", "flashdu_time_to_full_seconds",
                         "flashdu_growth_bytes_per_second"}.issubset(set(re.findall(r"flashdu_\w+", combined))))
        self.assertFalse(set(re.findall(r"flashdu_\w+", combined + rules)) - known)
        for name in ("FlashduScrapeDown", "FlashduExportMissing", "FlashduExportStale",
                     "FlashduWriterStale", "FlashduFullWithinDay"):
            self.assertIn("alert: " + name, rules)
        if shutil.which("promtool"):
            # Ask the native PromQL parser to compile dashboard expressions too.
            sample = [q.replace("$__rate_interval", "5m").replace("$job", "node")
                       .replace("$instance", ".*").replace("$directory", ".*") for q in expressions]
            temp = self.base / "panels.yml"
            temp.write_text(json.dumps({"groups": [{"name": "dashboard", "rules": [
                {"record": "panel_" + str(i), "expr": q} for i, q in enumerate(sample)]}]}))
            invoke("promtool", "check", "rules", RULES, temp)


if __name__ == "__main__":
    unittest.main(verbosity=2)
