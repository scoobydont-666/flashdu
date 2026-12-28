#!/usr/bin/env python3
"""Prove direct summary lookups and SQLite fallback against real watcher states."""

from contextlib import closing
import fcntl
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()


def totals(directory):
    entries = {}
    for path in [directory, *directory.rglob("*")]:
        info = path.lstat()
        entries[info.st_dev, info.st_ino] = (info.st_blocks * 512,
                                              0 if path.is_dir() else info.st_size)
    return tuple(map(sum, zip(*entries.values())))


class Live(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="flashdu-live-")
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.root = self.base / "data"
        self.deep = self.root / "left" / "inner"
        self.deep.mkdir(parents=True)
        self.payload = self.deep / "payload"
        self.payload.write_bytes(b"abc" * 5123)
        self.db = self.base / "usage.db"
        self.log = self.base / "watch.log"
        # This copy cannot dispatch to flashdu-core. A successful call proves
        # the client served the result without using SQLite as a fallback.
        self.direct = self.base / "flashdu"
        shutil.copy(BINARY, self.direct)
        self.proc = None
        self.addCleanup(self.stop)

    def cli(self, *args, client=None, ok=True):
        result = subprocess.run([client or BINARY, "--db", self.db, *args],
                                timeout=5, capture_output=True)
        if ok:
            self.assertEqual(result.returncode, 0, (args, result.stderr))
        else:
            self.assertGreater(result.returncode, 0, (args, result.stdout))
            self.assertTrue(result.stderr, args)
        return result

    def until(self, check):
        deadline = time.monotonic() + 5
        while True:
            if self.proc and self.proc.poll() is not None:
                self.fail(self.log.read_text())
            try:
                return check()
            except AssertionError as exc:
                if time.monotonic() >= deadline:
                    self.fail(f"{exc}\n{self.log.read_text()}")
                time.sleep(0.025)

    def state(self, state="ready", after=None):
        r = subprocess.run([BINARY, "--db", self.db, "status", "--json"], capture_output=True, timeout=5)
        self.assertEqual(r.returncode, 0 if state=="ready" else 3, r.stderr)
        info = json.loads(r.stdout)
        self.assertEqual(info["state"], state, info)
        if after is not None:
            self.assertGreater(info["generation"], after)
        return info["generation"]

    def start(self):
        with self.log.open("ab") as log:
            self.proc = subprocess.Popen(
                [BINARY, "--db", self.db, "watch", self.root, "--batch-ms", "20", "--rescan-sec", "0"],
                stdout=log, stderr=log)
        self.until(self.state)

    def stop(self, sig=signal.SIGTERM):
        proc, self.proc = self.proc, None
        if proc is None:
            return
        proc.send_signal(sig)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            self.fail("watch failed to exit")
        self.assertEqual(proc.returncode, -sig if sig == signal.SIGKILL else 0, self.log.read_text())

    def parity(self, *paths):
        expected = {p: totals(p) for p in paths}

        def check():
            for path, (allocated, apparent) in expected.items():
                row, = json.loads(self.cli("--json", "-s", path).stdout)
                self.assertEqual((row["allocated"], row["apparent"]), (allocated, apparent), path)
                for flag, count in [("-sB1", allocated), ("-sb", apparent)]:
                    result = self.cli(flag, path, client=self.direct)
                    self.assertEqual(result.stdout, f"{count}\t{path}\n".encode())
                    self.assertFalse(result.stderr)

        self.until(check)

    def missing(self, path):
        result = self.cli("-sb", path, ok=False)
        self.assertIn(b"path not indexed", result.stderr)

    def test_direct_lookup_move_delete_recreate(self):
        right = self.root / "right"
        right.mkdir()
        os.link(self.payload, right / "alias")
        self.start()
        self.parity(self.root, self.deep, right)
        # Negative control for the isolated executable.
        self.assertIn(b"flashdu-core",
                      self.cli("--json", "-s", self.root, client=self.direct, ok=False).stderr)
        current = self.deep.rename(self.deep.with_name("renamed"))
        self.parity(self.root, current)
        self.missing(self.deep)
        moved = current.rename(right / "moved")
        self.parity(self.root, self.deep.parent, right, moved)
        self.missing(current)
        shutil.rmtree(moved)
        self.until(lambda: self.missing(moved))
        moved.mkdir()
        (moved / "large").write_bytes(b"new" * 8954)
        self.parity(self.root, right, moved)
        # Grow beyond the initial table and verify the old and new paths.
        for i in range(32):
            (self.root / str(i)).mkdir()
        self.parity(self.root, moved, self.root / "0", self.root / "31")

    def test_reload_and_root_replacement(self):
        alias = self.base / "external"
        os.link(self.payload, alias)
        self.start()
        self.parity(self.root, self.deep)
        before = self.state()
        alias.write_bytes(b"changed through external name")
        self.proc.send_signal(signal.SIGHUP)
        self.until(lambda: self.state(after=before))
        self.parity(self.root, self.deep)
        old = self.cli("-sb", self.root).stdout
        before = self.state()
        self.root.rename(self.base / "removed")
        time.sleep(1.5)
        self.until(lambda: self.state("repairing"))
        cached = self.cli("-sb", self.root)
        self.assertEqual(cached.stdout, old)
        self.assertIn(b"repairing", cached.stderr)
        replacement = self.root / "other"
        replacement.mkdir(parents=True)
        file = replacement / "data"
        file.write_bytes(b"fresh tree")
        self.until(lambda: self.state(after=before))
        self.parity(self.root, replacement)
        self.missing(self.deep)
        file.write_bytes(b"watch still works")
        self.parity(self.root, replacement)

    def test_no_live_reads_after_stop_or_crash(self):
        for sig, state in [(signal.SIGTERM, "stopped"), (signal.SIGKILL, "stale")]:
            with self.subTest(state=state):
                self.start()
                self.parity(self.root, self.deep)
                cached = self.cli("-sb", self.deep).stdout
                self.stop(sig)
                self.state(state)
                self.payload.write_bytes(state.encode())
                result = self.cli("-sb", self.deep)
                self.assertEqual(result.stdout, cached)
                self.assertIn(state.encode(), result.stderr)
                self.missing(self.root / "unknown")

    def test_foreign_or_invalid_database_is_preserved(self):
        self.cli("-sb", self.root, ok=False)
        self.assertFalse(self.db.exists())
        for mode in ("malformed", "unrelated", "wrong_id"):
            with self.subTest(mode=mode):
                self.db.unlink(missing_ok=True)
                if mode == "malformed":
                    self.db.write_bytes(b"unrelated content" * 100)
                else:
                    with closing(sqlite3.connect(self.db)) as conn:
                        conn.execute("CREATE TABLE user_data(key TEXT)")
                        if mode == "wrong_id":
                            conn.execute("PRAGMA application_id=786")
                        conn.commit()
                self.db.chmod(0o600)
                previous = self.db.read_bytes()
                self.cli("scan", self.root, ok=False)
                self.assertEqual(self.db.read_bytes(), previous)
                self.assertFalse(Path(str(self.db) + "-live").exists())

    def test_database_directory_symlink(self):
        directory = self.base / "state"
        directory.mkdir(mode=0o700)
        alternate = self.base / "alias"
        alternate.symlink_to(directory, target_is_directory=True)
        self.db = alternate / "usage.db"
        self.start()
        self.parity(self.root, self.deep)
        self.db = directory / self.db.name
        self.parity(self.root, self.deep)
        self.cli("scan", self.root, ok=False)

    def test_stalled_reader_does_not_block_writes(self):
        self.start()
        self.parity(self.root, self.deep)
        generation = self.state()
        with Path(str(self.db) + "-live").open("rb") as f:
            # Simulate a reader paused while holding the lookup lock at byte 1.
            fcntl.lockf(f, fcntl.LOCK_SH, 1, 1)
            self.payload.write_bytes(b"changed")
            self.until(lambda: self.state(after=generation))
            row, = json.loads(self.cli("--json", "-s", self.deep).stdout)
            self.assertEqual(row["apparent"], 7)
        # After the reader exits no query may use the obsolete cache contents.
        self.assertEqual(self.cli("-sb", self.deep).stdout, f"7\t{self.deep}\n".encode())
        self.payload.write_bytes(b"cache reattached")
        self.parity(self.root, self.deep)

    def test_unrelated_cache_file_is_preserved(self):
        sidecar = Path(str(self.db) + "-live")
        sidecar.write_bytes(b"existing file")
        sidecar.chmod(0o600)
        self.start()
        fallback = self.cli("-sb", self.deep)
        self.assertEqual(fallback.stdout, f"{self.payload.stat().st_size}\t{self.deep}\n".encode())
        self.assertEqual(sidecar.read_bytes(), b"existing file")


if __name__ == "__main__":
    unittest.main(verbosity=2)
