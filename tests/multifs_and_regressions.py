#!/usr/bin/env python3
"""Exercise the live and SQLite paths, service protocol and upgrade boundaries."""
from contextlib import closing
import json
import os
from pathlib import Path
import signal
import socket
import sqlite3
import subprocess as sp
import tempfile
import time
import unittest

PROJECT = Path(__file__).resolve().parents[1]
BIN = Path(os.getenv("FLASHDU", PROJECT / "flashdu")).resolve()


class Regression(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="flashdu-verify-")
        self.addCleanup(work.cleanup)
        self.base = Path(work.name).resolve()
        self.root = self.base / "data"
        self.root.mkdir()
        self.db = self.base / "usage"
        self.live = Path(str(self.db) + "-live")
        self.cmd = [BIN, "--db", self.db]
        self.proc = None
        self.addCleanup(self.stop)

    def cli(self, *args, code=0):
        r = sp.run([*self.cmd, *args], capture_output=True, timeout=10)
        self.assertEqual(r.returncode, code, (args, r.stderr, r.stdout))
        return r.stdout

    def start(self, **env):
        self.proc = sp.Popen([*self.cmd, "watch", self.root, "--batch-ms", "20", "--rescan-sec", "0"],
                             env=dict(os.environ, **env), stderr=sp.PIPE)
        return self.ready()

    def ready(self, after=0):
        end = time.monotonic() + 10
        while time.monotonic() < end:
            self.assertIsNone(self.proc.poll())
            r = sp.run([*self.cmd, "status", "--json"], capture_output=True, timeout=5)
            if not r.returncode:
                info = json.loads(r.stdout)
                if info["generation"] > after:
                    return info
            time.sleep(.025)
        self.fail("watcher did not converge")

    def stop(self):
        if self.proc is not None:
            proc, self.proc = self.proc, None
            proc.terminate()
            try:
                _, errors = proc.communicate(timeout=8)
            except sp.TimeoutExpired:
                proc.kill()
                proc.communicate()
                self.fail("watcher timed out")
            self.assertEqual(proc.returncode, 0, errors)

    def test_prefix_leaf_and_units(self):
        child = self.root / "nested"
        child.mkdir()
        leaf = child / "payload"
        leaf.write_bytes(b"x" * 2001)
        alias = self.base / "alias"
        alias.symlink_to(self.root)
        link = child / "leaf"
        link.symlink_to("payload")
        self.start()
        for path in (alias, alias / "nested", alias / "nested" / "payload", alias / "nested" / "leaf"):
            row, = json.loads(self.cli("--json", "-s", path))
            self.assertEqual(row["path"], str(self.root / path.relative_to(alias)))
        self.assertEqual(row["kind"], "symlink")
        self.assertEqual(row["apparent"], 7)
        for unit, expected in (("1K", 2), ("kB", 3), ("2KiB", 1), ("1GB", 1), ("1T", 1)):
            self.assertEqual(int(self.cli("-s", "--apparent-size", "-B"+unit, leaf).split()[0]), expected)
        for bad in ("0", "-1", "2048Q", "8E", "4MBx"):
            self.cli("-s", "-B"+bad, child, code=1)

    def test_idle_writes_and_pulse(self):
        self.start()
        files = [self.db, Path(str(self.db)+"-wal"), self.live]
        # A reader may observe the first COMMIT before the startup checkpoint
        # or briefly pin it. Require WAL reclamation before the idle window.
        deadline = time.monotonic() + 10
        while files[1].stat().st_size and time.monotonic() < deadline:
            time.sleep(.05)
        self.assertEqual(files[1].stat().st_size, 0)
        before = [p.stat().st_mtime_ns for p in files]
        time.sleep(6)
        self.assertEqual(before, [p.stat().st_mtime_ns for p in files])
        status = self.ready()
        self.assertLess(status["heartbeat_age_s"], 5)
        self.assertEqual(status["generation"], 1)
        self.cli("report", "--require-live")
        self.stop()
        self.assertEqual(json.loads(self.cli("status", "--json", code=3))["state"], "stopped")

    def test_service_notify_and_shutdown(self):
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        except PermissionError:
            if os.getenv("GITHUB_ACTIONS"):
                raise
            self.skipTest("Unix datagram sockets are disabled on this host")
        with sock as listener:
            name = "flashdu-test-" + os.urandom(12).hex()
            listener.bind("\0" + name)
            listener.settimeout(5)
            self.start(NOTIFY_SOCKET="@"+name, WATCHDOG_USEC="2000000")
            self.assertIn(b"READY=1", listener.recv(512))
            for _ in range(3):
                self.assertIn(b"WATCHDOG=1", listener.recv(512))
            self.stop()
            self.assertIn(b"STOPPING=1", listener.recv(512))
            self.assertEqual(json.loads(self.cli("status", "--json", code=3))["state"], "stopped")

    def test_retry_fast_cache_and_repeated_in_process_lookup(self):
        (self.root / "child").mkdir()
        self.live.write_bytes(b"reserved by another process")
        self.live.chmod(0o600)
        info = self.start()
        self.assertEqual(self.live.read_bytes(), b"reserved by another process")
        self.live.unlink()
        self.proc.send_signal(signal.SIGHUP)
        self.ready(info["generation"])
        binary = self.base / "lookup"
        sp.run(["g++", "-std=c++17", "-I", PROJECT / "src", "-x", "c++", "-", "-o", binary],
               input=b"""
#include "live.hpp"
#include <sys/resource.h>
int main(int, char** args) {
    rlimit limit{64,64};
    if (setrlimit(RLIMIT_NOFILE, &limit)) return 1;
    live_api::Reply result{};
    for (int i=0; i<1024; ++i) {
        if (!live_api::lookup(args[1],args[2],strlen(args[2]),result)) return 2;
        if (live_api::lookup(args[1],args[3],strlen(args[3]),result)) return 3;
    }
    return 0;
}
""", check=True)
        sp.run([binary, self.db, self.root / "child", self.root / "missing"], check=True, timeout=10)

    def test_v2_migration_with_old_cache_and_existing_history(self):
        (self.root / "child").mkdir()
        self.start()
        self.stop()
        before = json.loads(self.cli("history", self.root / "child", "--json"))
        self.assertTrue(before)
        with closing(sqlite3.connect(self.db)) as conn:
            conn.executescript("""
                PRAGMA user_version=2;
                DROP INDEX by_inode;
                CREATE INDEX by_inode ON nodes(ino) WHERE kind<>1;
                ALTER TABLE tl_dirs DROP COLUMN parent_dev;
                UPDATE meta SET v='1' WHERE k='timeline_version';
            """)
        with self.live.open("r+b") as cache:
            cache.write((0x4644554c49564501).to_bytes(8, os.sys.byteorder))
        self.start()
        with closing(sqlite3.connect(self.db)) as conn:
            self.assertEqual(conn.execute("PRAGMA user_version").fetchone()[0], 3)
            self.assertEqual([r[2] for r in conn.execute("PRAGMA index_info(by_inode)")], ["dev", "ino"])
        self.assertEqual(json.loads(self.cli("history", self.root/"child", "--json")), before)
        self.assertEqual(int.from_bytes(self.live.read_bytes()[:8], os.sys.byteorder), 0x4644554c49564502)

    def test_dense_unrelated_links_and_repeated_moves(self):
        left, right = self.root/"left", self.root/"right"
        left.mkdir()
        right.mkdir()
        for i in range(2000):
            file = left / str(i)
            file.touch()
            os.link(file, right / str(i))
        moving = left / "moving"
        moving.mkdir()
        (moving / "inside").write_bytes(b"abc")
        info = self.start()
        for target in (right, left, right):
            moving = moving.rename(target / "moving")
            info = self.ready(info["generation"])
            self.assertEqual(int(self.cli("-sb", moving).split()[0]), 3)
        self.assertGreaterEqual(info["move_count"], 3)
        self.assertGreater(info["move_total_ns"], 0)

    def test_forged_wall_clock_pid_is_not_a_live_writer(self):
        self.cli("scan", self.root)
        self.cli("status", "--json", code=3)
        with closing(sqlite3.connect(self.db)) as conn:
            conn.executemany("UPDATE meta SET v=? WHERE k=?",
                [("ready", "state"), (str(os.getpid()), "pid"), (str(int(time.time())+3600), "heartbeat")])
            conn.commit()
        self.assertEqual(json.loads(self.cli("status", "--json", code=3))["state"], "stale")
        self.cli("--require-live", "-s", self.root, code=1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
