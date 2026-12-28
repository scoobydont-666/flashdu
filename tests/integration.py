#!/usr/bin/env python3
"""Exercise the installed CLI, real inotify events and GNU du's accounting."""

import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()
ENV = dict(os.environ, LC_ALL="C")
# Isolate the GNU du oracle from the caller's shell settings.
for key in ("DU_BLOCK_SIZE", "BLOCK_SIZE", "BLOCKSIZE", "POSIXLY_CORRECT"):
    ENV.pop(key, None)


def du(path, apparent):
    units = ["-b"] if apparent else ["-B1"]
    return int(subprocess.check_output(["du", "-sx", *units, "--", path], env=ENV, timeout=10).split(b"\t", 1)[0])


def directory_bytes(path):
    if path.is_symlink() or not path.is_dir():
        return 0
    return sum(os.stat(parent).st_size for parent, _, _ in os.walk(path))


class FlashduTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="flashdu-test-")
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.root = self.base / "data"
        self.root.mkdir()
        # Older coreutils includes directory metadata in --apparent-size.
        # Detect that behavior with an empty directory, without version parsing.
        self.du_counts_dirs = du(self.root, True) > 0
        self.db = self.base / "state" / "usage.db"
        self.db.parent.mkdir(mode=0o700)
        self.daemon = None
        self.log = self.base / "watch.log"
        self.addCleanup(self.stop)

    def command(self, *args):
        return [str(BINARY), "--db", str(self.db), *map(str, args)]

    def run_cli(self, *args, ok=True):
        result = subprocess.run(
            self.command(*args), env=ENV, capture_output=True, text=True, encoding="utf-8", timeout=5
        )
        self.assertEqual(
            result.returncode == 0, ok, f"{args!r} exited {result.returncode}: {result.stderr} {result.stdout}"
        )
        if not ok:
            self.assertGreater(result.returncode, 0, f"{args!r} died by signal")
        return result.stdout

    def eventually(self, check, timeout=5):
        deadline = time.monotonic() + timeout
        while True:
            if self.daemon and self.daemon.poll() is not None:
                self.fail(f"watch exited {self.daemon.returncode}: {self.log.read_text()}")
            try:
                check()
                return
            except (AssertionError, json.JSONDecodeError) as exc:
                if time.monotonic() >= deadline:
                    log = self.log.read_text() if self.log.exists() else ""
                    self.fail(f"Did not converge within {timeout}s. Last check: {exc}\n{log}")
                time.sleep(0.04)

    def status(self):
        info = json.loads(self.run_cli("status", "--json"))
        self.assertEqual(info.get("root"), str(self.root))
        self.assertIn("state", info)
        return info["state"]

    def start(self, rescan=3600):
        with self.log.open("ab") as log:
            # Except for the explicit repair test, the polling deadline is much
            # shorter than a scheduled rescan so change tests require events.
            self.daemon = subprocess.Popen(
                self.command("watch", self.root, "--batch-ms", "50", "--rescan-sec", rescan),
                stdout=log,
                stderr=log,
                env=ENV,
            )
        self.eventually(lambda: self.assertEqual(self.status(), "ready"))

    def stop(self):
        proc, self.daemon = self.daemon, None
        if proc is None:
            return
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            self.fail("watch did not terminate after SIGTERM")
        self.assertEqual(proc.returncode, 0, self.log.read_text())

    def summary(self, path):
        rows = json.loads(self.run_cli("--json", "-s", path))
        self.assertEqual(len(rows), 1)
        row = rows[0]
        self.assertEqual(row["path"], str(path))
        self.assertIsInstance(row["items"], int)
        return row["allocated"], row["apparent"]

    def expected(self, path, apparent):
        raw = du(path, apparent)
        return raw - directory_bytes(path) if apparent and self.du_counts_dirs else raw

    def parity(self, *paths):
        for path in paths:
            # Independent invocations intentionally count a shared inode once
            # within each subtree, including both siblings and their parent.
            self.assertEqual(self.summary(path), (self.expected(path, False), self.expected(path, True)), str(path))

    def changed(self, *paths):
        self.eventually(lambda: self.parity(self.root, *paths))

    def test_scan_units_depth_symlinks_and_offline_cache(self):
        outer = self.root / "one"
        inner = outer / "two"
        inner.mkdir(parents=True)
        regular = inner / "payload"
        regular.write_bytes(b"A" * 9501)
        sparse = self.root / "sparse"
        with sparse.open("wb") as f:
            f.truncate(8 * 1024 * 1024 + 7)
        (outer / "loop").symlink_to(self.root)
        (self.root / "broken").symlink_to("missing")
        self.run_cli("scan", self.root)
        self.assertIn(self.status(), ("snapshot", "stopped"))
        self.parity(self.root, outer, inner, regular, sparse, outer / "loop", self.root / "broken")
        for opts, apparent in [(["-s", "-B1"], False), (["-sb"], True)]:
            output = self.run_cli(*opts, self.root).rstrip("\n")
            self.assertEqual(output.split(maxsplit=1), [str(self.expected(self.root, apparent)), str(self.root)])
        shallow = self.run_cli("-d", "1", self.root)
        self.assertEqual({line.split(maxsplit=1)[1] for line in shallow.splitlines()}, {str(self.root), str(outer)})
        self.assertIn(str(regular), self.run_cli("-ah", self.root))
        cached = self.summary(self.root)
        regular.unlink()
        self.assertEqual(self.summary(self.root), cached)
        self.run_cli("scan", self.root)
        self.parity(self.root, inner)
        self.run_cli("-s", regular, ok=False)
        self.run_cli("-s", self.base / "data2", ok=False)

    def test_watch_open_writes_truncation_and_atomic_replace(self):
        self.start()
        path = self.root / "active.log"
        with path.open("wb", buffering=0) as f:
            f.write(b"a" * 5001)
            self.changed(path)
            f.write(b"b" * 19000)
            self.changed(path)
            f.truncate(23)
            self.changed(path)
        staging = self.base / "new-file"
        staging.write_bytes(b"new" * 2704)
        staging.replace(path)
        self.changed(path)
        path.unlink()
        self.changed()
        self.run_cli("-s", path, ok=False)

    def test_top_and_lossless_paths(self):
        folder = self.root / "folder"
        folder.mkdir()
        (folder / "largest file").write_bytes(b"x" * 5100)
        first = self.root / "a\nb"
        second = self.root / "z"
        for path in (first, second):
            path.write_bytes(b"tie" * 1000)
        raw = self.root / os.fsdecode(b"non-utf8-\xff")
        raw.write_bytes(b"raw")
        self.run_cli("scan", self.root)
        top = json.loads(self.run_cli("--json", "-b", "--top", "3", self.root))
        self.assertEqual([row["path"] for row in top], list(map(str, (folder, first, second))))
        for path in (first, raw):
            output = subprocess.check_output(
                self.command("-sb", "-0", path), env=ENV, stderr=subprocess.PIPE, timeout=5
            )
            self.assertEqual(output, str(path.stat().st_size).encode() + b"\t" + os.fsencode(path) + b"\0")
        (row,) = json.loads(self.run_cli("--json", "-s", raw))
        self.assertEqual(bytes.fromhex(row["path_hex"]), os.fsencode(raw))

    def test_hard_link_counts_are_per_subtree(self):
        left, right = self.root / "left", self.root / "right"
        left.mkdir()
        right.mkdir()
        original = left / "file"
        alias = right / "alias"
        sibling = left / "sibling"
        original.write_bytes(b"x" * 9000)
        os.link(original, alias)
        self.start()
        self.changed(left, right, original, alias)
        os.link(alias, sibling)
        self.changed(left, right, sibling)
        alias.write_bytes(b"y" * 14444)
        self.changed(left, right, original, alias, sibling)
        original.unlink()
        alias.unlink()
        self.changed(left, right, sibling)
        self.run_cli("-s", original, ok=False)
        self.run_cli("-s", alias, ok=False)
        # Also exercise the first transition from a single link to two.
        os.link(sibling, alias)
        self.changed(left, right, alias)
        alias.unlink()
        sibling.unlink()
        self.changed(left, right)

    def test_directory_moves_and_burst(self):
        a, b = self.root / "a", self.root / "b"
        a.mkdir()
        b.mkdir()
        self.start()
        incoming = self.base / "incoming"
        (incoming / "deep").mkdir(parents=True)
        for i in range(300):
            (incoming / "deep" / str(i)).write_bytes(b"z" * (i + 1))
        origin = incoming.rename(a / "tree")
        self.changed(a, origin / "deep")
        moved = origin.rename(b / "moved")
        self.changed(a, b, moved / "deep")
        self.run_cli("-s", origin, ok=False)
        deep = moved / "deep"
        for i in range(300):
            file = deep / str(i)
            if i % 3 == 0:
                file.unlink()
            elif i % 3 == 1:
                file.rename(a / str(i))
            else:
                file.write_bytes(b"w" * (7000 + i))
        self.changed(a, b, deep, deep / "296", a / "298")
        moved.rename(incoming)
        self.changed(b)
        self.run_cli("-s", moved, ok=False)
        (incoming / "deep" / "outside").write_bytes(b"outside")
        (b / "inside").write_bytes(b"inside")
        self.changed(b, b / "inside")

    def test_single_writer_and_restart_reconciliation(self):
        payload = self.root / "payload"
        payload.write_bytes(b"old")
        self.start()
        self.run_cli("scan", self.root, ok=False)
        self.run_cli("watch", self.root, ok=False)
        self.changed(payload)
        self.stop()
        self.assertEqual(self.status(), "stopped")
        cached = self.summary(self.root)
        payload.unlink()
        new = self.root / "new"
        new.write_bytes(b"new" * 5000)
        self.assertEqual(self.summary(self.root), cached)
        self.start()
        self.changed(new)
        self.run_cli("-s", payload, ok=False)

    def test_replacing_directory_with_symlink_and_back(self):
        current = self.root / "current"
        current.mkdir()
        (current / "old").write_bytes(b"old")
        self.start()
        retired = current.rename(self.base / "retired")
        current.symlink_to(retired, target_is_directory=True)
        self.changed(current)
        self.run_cli("-s", current / "old", ok=False)
        current.unlink()
        current.mkdir()
        latest = current / "new"
        latest.write_bytes(b"new")
        self.changed(current, latest)
        latest.write_bytes(b"new" * 3276)
        self.changed(current, latest)

    def test_crash_detection_and_recovery(self):
        path = self.root / "journal"
        self.start()
        path.write_bytes(b"committed" * 512)
        self.changed(path)
        self.daemon.kill()
        self.daemon.wait(timeout=5)
        self.daemon = None
        self.assertEqual(self.status(), "stale")
        self.parity(self.root, path)
        path.write_bytes(b"changed while offline")
        self.start()
        self.changed(path)

    def test_reconcile_write_via_outside_hard_link(self):
        inside = self.root / "inside"
        outside = self.base / "outside"
        inside.write_bytes(b"before")
        os.link(inside, outside)
        self.start(rescan=1)
        self.parity(self.root, inside)
        # Directory watches don't see writes through the external name.
        outside.write_bytes(b"after" * 3000)
        self.changed(inside)

    def test_state_files_excluded_and_json_paths(self):
        self.db = self.root / ".index" / "db"
        self.db.parent.mkdir(mode=0o700)
        payload = self.root / 'a "quote"\nback\\slash\tfile'
        payload.write_bytes(b"bytes")
        neighbor = self.db.parent / "db-backup"
        neighbor.write_bytes(b"count this too")
        self.start()

        def check():
            self.parity(payload, neighbor)
            stats = [path.lstat() for path in (self.root, payload, self.db.parent, neighbor)]
            self.assertEqual(
                self.summary(self.root),
                (sum(s.st_blocks * 512 for s in stats), payload.stat().st_size + neighbor.stat().st_size),
            )
            self.run_cli("-s", self.db, ok=False)

        self.eventually(check)
        payload.write_bytes(b"updated" * 1000)
        self.eventually(check)

    def test_scan_truncates_wal_and_quiet_flag(self):
        data = self.root / "blob"
        data.write_bytes(b"x" * 65536)
        self.run_cli("scan", self.root)
        wal = Path(str(self.db) + "-wal")
        if wal.exists():
            self.assertEqual(wal.stat().st_size, 0, "scan should truncate -wal on exit")
        noisy = subprocess.run(
            self.command("-s", self.root), env=ENV, capture_output=True, text=True, encoding="utf-8", timeout=5
        )
        self.assertEqual(noisy.returncode, 0)
        self.assertIn("serving cached totals", noisy.stderr)
        quiet = subprocess.run(
            self.command("-q", "-s", self.root), env=ENV, capture_output=True, text=True, encoding="utf-8", timeout=5
        )
        self.assertEqual(quiet.returncode, 0)
        self.assertEqual(quiet.stderr, "")
        self.assertEqual(quiet.stdout, noisy.stdout)
        # Quiet suppresses advisory notice, never actual lookup errors.
        missing = subprocess.run(
            self.command("--quiet", "-s", self.base / "nope"),
            env=ENV,
            capture_output=True,
            text=True,
            encoding="utf-8",
            timeout=5,
        )
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("path not indexed", missing.stderr)

    def test_permission_denied_includes_path_and_symlinked_root_query(self):
        if os.geteuid() == 0:
            self.skipTest("root bypasses chmod 000")
        locked = self.root / "locked_dir"
        locked.mkdir()
        (locked / "secret").write_bytes(b"s" * 4096)
        locked.chmod(0o000)
        self.addCleanup(lambda: locked.chmod(0o700))
        res = subprocess.run(
            self.command("scan", self.root), env=ENV, capture_output=True, text=True, encoding="utf-8", timeout=5
        )
        self.assertEqual(res.returncode, 2)
        info = json.loads(self.run_cli("status", "--json"))
        self.assertGreaterEqual(info["errors"], 1)
        self.assertIn(str(locked), info["reason"])
        self.assertIsInstance(info.get("skipped_paths"), list)
        # Querying via a symlinked alias of the root must resolve consistently with scan's canonical root.
        alias = self.base / "root-link"
        alias.symlink_to(self.root, target_is_directory=True)
        out = subprocess.run(
            self.command("-q", "-s", "-B1", alias), env=ENV, capture_output=True, text=True, encoding="utf-8", timeout=5
        )
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual(
            out.stdout.split(maxsplit=1)[0], self.run_cli("-q", "-s", "-B1", self.root).split(maxsplit=1)[0]
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
