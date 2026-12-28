#!/usr/bin/env python3
"""Linux mount IDs, cross-device inode collisions and delayed block accounting."""
from contextlib import closing
import ctypes
import errno
import json
import os
from pathlib import Path
import shlex
import sqlite3
import subprocess
import tempfile
import time
import unittest

from churn import filesystem

PROJECT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("FLASHDU", PROJECT / "flashdu")).resolve()


class Identity(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory(prefix="flashdu-identity-build-")
        cls.addClassCleanup(work.cleanup)
        cls.fixture = Path(work.name).resolve() / "fixture"
        sources = [p for p in sorted((PROJECT / "src").glob("*.cpp"))
                   if p.name not in ("index.cpp", "kernel.cpp")]
        command = shlex.split(os.environ.get("CXX", "c++")) + [
            "-std=c++17", "-D_FILE_OFFSET_BITS=64", '-DFLASHDU_VERSION="fixture"',
            "-Wall", "-Wextra", "-Wpedantic", "-Wformat=2", "-Wshadow"]
        if "ASAN_OPTIONS" in os.environ:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
        subprocess.run([*command, "tests/identity_fixture.cpp", *sources,
                        "-l:libsqlite3.so.0", "-lcrypto", "-pthread", "-o", cls.fixture],
                       cwd=PROJECT, check=True, timeout=240)

    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="flashdu-identity-")
        self.addCleanup(work.cleanup)
        self.base = Path(work.name).resolve()
        self.root = self.base / "tree"
        self.root.mkdir()
        self.db = self.base / "index.db"
        self.log = self.base / "watch.log"

    def start(self, mode="native", state="ready", watcher=None):
        with self.log.open("wb") as log:
            self.proc = subprocess.Popen(
                [watcher or self.fixture, "--db", self.db, "watch", self.root,
                 "--batch-ms", "15", "--rescan-sec", "0"],
                stdout=log, stderr=log, env=dict(os.environ, FLASHDU_FIXTURE_MODE=mode))
        self.addCleanup(self.stop)
        self.until(lambda: self.meta().get("state") == state)

    def stop(self):
        self.proc.terminate()
        try:
            self.assertEqual(self.proc.wait(timeout=10), 0, self.log.read_text())
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait()

    def meta(self):
        if not self.db.exists():
            return {}
        with closing(sqlite3.connect(self.db.as_uri() + "?mode=ro", uri=True)) as db:
            if not db.execute("SELECT 1 FROM sqlite_master WHERE name='meta'").fetchone():
                return {}
            return dict(db.execute("SELECT k,v FROM meta"))

    def until(self, check):
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            self.assertIsNone(self.proc.poll(), self.log.read_text())
            if check():
                return
            time.sleep(.025)
        self.fail(f"failed to converge with {self.meta()}\n{self.log.read_text()}")

    def rows(self):
        output = subprocess.check_output([BINARY, "--db", self.db, "--json", "-a", self.root],
                                         timeout=5)
        return {r["path"]: (r["allocated"], r["apparent"], r["items"], r["kind"])
                for r in json.loads(output)}

    def parity(self):
        # Independent lstat oracle uses the real file identities. The fixture
        # maps each hard-link group to an equivalent synthetic identity.
        self.until(lambda: self.rows() == filesystem(self.root))

    def test_collisions_survive_updates_moves_and_unlinks(self):
        left, right = self.root / "left", self.root / "right"
        moved = left / "moved"
        moved.mkdir(parents=True)
        right.mkdir()
        for label, size in (("red", 251), ("blue", 7201)):
            original = moved / (label + "-file")
            original.write_bytes(bytes(size))
            os.link(original, right / (label + "-alias"))
        (self.root / "fixture-link").symlink_to("right/blue-alias")
        self.start()
        self.parity()
        with closing(sqlite3.connect(self.db)) as db:
            self.assertEqual([r[2] for r in db.execute("PRAGMA index_info(by_inode)")],
                             ["dev", "ino"])
            self.assertEqual(db.execute("SELECT COUNT(*),COUNT(DISTINCT dev) "
                                        "FROM nodes WHERE kind<>1 AND ino=123").fetchone(), (5, 3))
        (right / "red-alias").write_bytes(bytes(8197))
        self.parity()
        moved = moved.rename(right / "moved")
        self.parity()
        (right / "red-alias").unlink()
        self.parity()
        moved = moved.rename(left / "moved")
        self.parity()
        (moved / "blue-file").write_bytes(b"new")
        (moved / "blue-file").unlink()
        self.parity()
        (moved / "red-file").unlink()
        moved.rmdir()
        self.parity()
        self.assertEqual(int(self.meta()["move_count"]), 2)

    def test_no_mount_id_keeps_synthetic_files(self):
        (self.root / "red-file").write_bytes(b"hello")
        (self.root / "fixture-link").symlink_to("red-file")
        self.start("legacy")
        self.parity()
        (self.root / "blue-file").write_bytes(b"independent")
        self.parity()
        self.assertEqual(self.meta()["skipped"], "0")

    def test_same_device_submount_and_error_are_distinct(self):
        (self.root / "normal").touch()
        (self.root / "other-mount").mkdir()
        (self.root / "other-mount" / "hidden").touch()
        (self.root / "unreadable-mount").touch()
        self.start("mount", state="degraded")
        meta = self.meta()
        self.assertEqual((meta["skipped"], meta["errors"]), ("1", "1"))
        self.assertEqual(set(self.rows()), {str(self.root), str(self.root / "normal")})

    def test_reclaim_without_event_or_rescan(self):
        path = self.root / "speculative"
        path.write_bytes(bytes(7245))
        self.start()
        self.assertEqual(self.rows()[str(path)][0], 64 * 1024 * 1024)
        self.until(lambda: int(self.meta()["allocation_checks"]) >= 2)
        self.parity()
        self.assertEqual(self.meta()["events"], "0")

    def test_real_keep_size_does_not_rearm_timer(self):
        path = self.root / "preallocated"
        libc = ctypes.CDLL(None, use_errno=True)
        fallocate = getattr(libc, "fallocate64", None) or libc.fallocate
        fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int64, ctypes.c_int64]
        with path.open("wb") as file:
            file.write(b"x")
            file.flush()
            if fallocate(file.fileno(), 1, 0, 1 << 20):  # FALLOC_FL_KEEP_SIZE
                err = ctypes.get_errno()
                if err in (errno.EOPNOTSUPP, errno.ENOSYS, errno.EINVAL):
                    self.skipTest("filesystem lacks KEEP_SIZE")
                raise OSError(err, os.strerror(err))
        if path.stat().st_blocks * 512 <= 65537:
            self.skipTest("filesystem released the reservation at close")
        os.link(path, self.root / "second-name")
        self.start(watcher=BINARY)
        self.until(lambda: int(self.meta()["allocation_checks"]) >= 2)
        self.parity()
        first = self.meta()
        time.sleep(.65)
        second = self.meta()
        self.assertEqual(second["allocation_checks"], "2")
        self.assertEqual(second["generation"], first["generation"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
