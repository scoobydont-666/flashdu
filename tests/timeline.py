#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check temporal paths against live edits and forecasts against exact synthetic readings."""

from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()
MINUTE = 60000


class Timeline(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="flashdu-timeline-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.db = self.base / "usage.db"
        self.root = self.base / "data"
        self.root.mkdir()
        self.cmd = [BINARY, "--db", self.db]
        self.proc = None
        self.log = self.base / "watch.log"
        self.addCleanup(self.stop)

    def cli(self, *args, ok=True):
        r = subprocess.run(self.cmd + list(args), capture_output=True, timeout=5)
        if ok:
            self.assertEqual(r.returncode, 0, (args, r.stderr))
        else:
            self.assertGreater(r.returncode, 0, (args, r.stdout))
        return r

    def rows(self, *args):
        return json.loads(self.cli(*args, "--json").stdout)

    def start(self):
        with self.log.open("ab") as log:
            self.proc = subprocess.Popen(
                self.cmd + ["watch", self.root, "--batch-ms", "20", "--rescan-sec", "0"],
                stdout=log, stderr=log)
        self.wait_for(lambda: self.assertEqual(self.rows("status")["state"], "ready"))

    def stop(self):
        if self.proc:
            proc, self.proc = self.proc, None
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                self.fail("watch did not exit")
            self.assertEqual(proc.returncode, 0, self.log.read_text())

    def wait_for(self, check):
        deadline = time.monotonic() + 5
        while True:
            self.assertIsNone(self.proc.poll(), self.log.read_text())
            try:
                check()
                return
            except AssertionError as error:
                if time.monotonic() >= deadline:
                    self.fail(f"{error}\n{self.log.read_text()}")
                time.sleep(0.025)

    def test_incremental_history_moves_and_restart(self):
        old = self.root / "old"
        deep = old / "deep"
        deep.mkdir(parents=True)
        leaf = deep / "payload"
        leaf.write_bytes(b"abc")
        other = self.root / "other"
        other.mkdir()
        self.start()
        initial, = self.rows("history", deep)
        self.assertEqual(initial["apparent"], 3)
        leaf.write_bytes(b"x" * 8000)
        self.wait_for(lambda: self.assertEqual(self.rows("history", deep)[-1]["apparent"], 8000))
        change, = self.rows("growth", "--since", str(initial["at_ms"]))
        self.assertEqual((change["path"], change["delta_apparent"]), (str(old), 7997))
        before_move = self.rows("history", old)[-1]["at_ms"]
        destination = old.rename(other / "moved")
        after = destination / "deep"
        self.wait_for(lambda: self.assertEqual(self.rows("history", deep)[-1]["change"], "removed"))
        self.assertEqual([r["change"] for r in self.rows("history", deep)],
                         ["baseline", "changed", "removed"])
        seen, = self.rows("history", after)
        self.assertEqual((seen["change"], seen["apparent"]), ("added", 8000))
        growth = self.rows("growth", "--since", str(before_move), "--apparent-size")
        self.assertEqual([(r["path"], r["delta_apparent"]) for r in growth],
                         [(str(other), 8000), (str(old), -8000)])
        largest, = self.rows("growth", "--since", str(before_move), "--apparent-size", "--top", "1")
        self.assertGreaterEqual(largest.pop("to_ms"), growth[0].pop("to_ms"))
        self.assertEqual(largest, growth[0])
        self.stop()
        # A restart can assign every directory a different SQL node ID.
        (self.root / "new").mkdir()
        (after / "payload").write_bytes(b"offline")
        self.start()
        self.assertEqual([r["apparent"] for r in self.rows("history", after)], [8000, 7])
        self.assertEqual(self.rows("history", after, "--top", "1")[0]["apparent"], 7)
        self.assertEqual(self.rows("history", deep)[-1]["change"], "removed")
        (after / "payload").unlink()
        after.rmdir()
        self.wait_for(lambda: self.assertEqual(self.rows("history", after)[-1]["change"], "removed"))
        self.assertEqual(self.rows("history", after)[-1]["items"], 0)
        self.cli("history", self.base / "data2", ok=False)

    def test_upgrade_existing_v1(self):
        # Original tables without any timeline extensions, including a complete
        # generation. Upgrade must preserve the root binding and generation.
        with closing(sqlite3.connect(self.db)) as conn:
            conn.executescript("""
                PRAGMA application_id=1178883377;
                PRAGMA user_version=1;
                CREATE TABLE meta(k TEXT PRIMARY KEY,v TEXT NOT NULL) WITHOUT ROWID;
                CREATE TABLE nodes(id INTEGER PRIMARY KEY,parent INTEGER NOT NULL,name TEXT NOT NULL,
                    kind INTEGER NOT NULL,dev INTEGER NOT NULL,ino INTEGER NOT NULL,own_alloc INTEGER NOT NULL,
                    own_size INTEGER NOT NULL,alloc INTEGER NOT NULL,size INTEGER NOT NULL,
                    items INTEGER NOT NULL,UNIQUE(parent,name));
                INSERT INTO nodes VALUES(1,0,'',1,1,1,0,0,0,0,1);
            """)
            conn.executemany("INSERT INTO meta VALUES(?,?)",
                             [("root", str(self.root)), ("generation", "13"), ("state", "snapshot")])
            conn.commit()
        self.db.chmod(0o600)
        self.assertIn(b"timeline", self.cli("history", ok=False).stderr)
        self.cli("scan", self.root)
        self.assertEqual(json.loads(self.cli("status","--json",ok=False).stdout)["generation"], 14)
        initial = self.rows("history")
        self.assertEqual(len(initial), 1)
        self.assertEqual(initial[0]["path"], str(self.root))
        self.cli("scan", self.root)
        self.assertEqual(self.rows("history"), initial)
        self.cli("scan", self.base, ok=False)

    def test_directory_capture_and_expiry(self):
        unchanged = self.root / "fixed"
        unchanged.mkdir()
        (unchanged / "file").write_bytes(b"stable")
        raw = self.root / os.fsdecode(b'dir-\xff-\n')
        raw.mkdir()
        self.cli("scan", self.root)
        row, = self.rows("history", raw)
        self.assertEqual(bytes.fromhex(row["path_hex"]), os.fsencode(raw))
        with closing(sqlite3.connect(self.db)) as conn:
            self.assertEqual(conn.execute("SELECT count(*) FROM tl_dirs").fetchone()[0], 3)
            conn.execute("INSERT INTO tl_dirs VALUES(99,99,99,'old',1,2,10,10,1,99)")
            conn.execute("INSERT INTO tl_space VALUES(1,99,99,99,100,80,20,1)")
            conn.execute("UPDATE meta SET v='0' WHERE k='tl_pruned_ms'")
            conn.commit()
        self.cli("scan", self.root)
        with closing(sqlite3.connect(self.db)) as conn:
            self.assertEqual(conn.execute("SELECT count(*) FROM tl_dirs").fetchone()[0], 3)
            self.assertEqual(conn.execute("SELECT count(*) FROM tl_space WHERE at_ms=1").fetchone()[0], 0)
        self.assertEqual(len(self.rows("history", unchanged, "--since", "24h")), 1)

    def test_real_volume_sample(self):
        self.cli("scan", self.root)
        volume = os.statvfs(self.root)
        sample, = self.rows("forecast")
        self.assertEqual(sample["status"], "insufficient_data")
        self.assertIsNone(sample["eta_seconds"])
        self.assertEqual(sample["total_bytes"], volume.f_blocks * volume.f_frsize)
        self.assertTrue(0 <= sample["available_bytes"] <= sample["total_bytes"])
        self.assertEqual(sample["available_bytes"] % volume.f_frsize, 0)
        self.assertIsNone(sample["filesystem_bytes_per_second"])

    def test_forecast_independent_rates_and_guard_conditions(self):
        self.cli("scan", self.root)
        end = time.time_ns() // 1_000_000
        points = [(end - 2 * MINUTE, 1, 1, 1, 200000, 120000, 10000, 1),
                  (end - MINUTE, 1, 1, 1, 200000, 114000, 9580, 1),
                  (end, 1, 1, 1, 200000, 108000, 9160, 1)]

        def project(series, *args):
            with closing(sqlite3.connect(self.db)) as conn:
                conn.execute("DELETE FROM tl_space")
                conn.executemany("INSERT INTO tl_space VALUES(?,?,?,?,?,?,?,?)", series)
                conn.commit()
            return self.rows("forecast", *args)[0]

        def modify(index, value, row=-1):
            altered = [list(p) for p in points]
            altered[row][index] = value
            return altered

        result = project(points)
        self.assertEqual(result["status"], "growing")
        self.assertEqual(result["filesystem_bytes_per_second"], 100)
        self.assertEqual(result["root_bytes_per_second"], -7)
        self.assertEqual(result["eta_seconds"], 1080)
        self.assertEqual(result["full_at_ms"], end + 1080000)
        self.assertEqual(project(points, "--since", str(end - MINUTE))["status"], "insufficient_data")
        for status, series in [
            ("insufficient_data", points[:2]),
            ("insufficient_data", []),
            ("no_growth", modify(5, 125000)),
            ("reset", modify(3, 999)),
            ("reset", modify(4, 300000)),
            ("reset", modify(7, 0, 1)),
            ("reset", modify(0, end - 30 * MINUTE, 0)),
            ("stale", [(p[0] - 4 * MINUTE, *p[1:]) for p in points]),
            ("unavailable", modify(7, 0)),
        ]:
            with self.subTest(status=status, series=series):
                result = project(series)
                self.assertEqual(result["status"], status)
                self.assertIsNone(result["eta_seconds"])
                self.assertIsNone(result["full_at_ms"])
        self.assertEqual(project(modify(5, 0))["eta_seconds"], 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
