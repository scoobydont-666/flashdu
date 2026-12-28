#!/usr/bin/env python3
"""Force a real Linux inotify queue overflow without changing any kernel settings."""

import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()


class Overflow(unittest.TestCase):
    def test_rebuild_and_rearm(self):
        limit = int(Path("/proc/sys/fs/inotify/max_queued_events").read_text())
        tmp = tempfile.TemporaryDirectory(prefix="flashdu-overflow-")
        self.addCleanup(tmp.cleanup)
        base = Path(tmp.name).resolve()
        root = base / "root"
        root.mkdir()
        left, right = root / "left", root / "right"
        left.write_bytes(b"move me")
        old = root / "before"
        old.write_bytes(b"before")
        log = base / "watch.log"
        cmd = [BINARY, "--db", base / "index.db"]
        with log.open("wb") as out:
            proc = subprocess.Popen(cmd + ["watch", root, "--batch-ms", "20", "--rescan-sec", "0"],
                                    stdout=out, stderr=out)

        def query(*args):
            result = subprocess.run(cmd + list(args), timeout=5, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout)

        def check_ready(after=None):
            # The fixture has no hard links. Verify allocated bytes with du
            # and apparent bytes directly, omitting directory st_size.
            allocated = int(subprocess.check_output(
                ["du", "-sx", "-B1", "--", root], timeout=5).split(b"\t")[0])
            files = [p for p in root.rglob("*") if p.is_file()]
            apparent = sum(p.stat().st_size for p in files)
            deadline = time.monotonic() + 10
            while True:
                self.assertIsNone(proc.poll(), log.read_text())
                try:
                    status = query("status", "--json")
                    self.assertEqual(status["state"], "ready", status)
                    if after is not None:
                        self.assertGreater(status["overflows"], 0, status)
                        self.assertGreater(status["generation"], after, status)
                    rows = query("--json", "-a", root)
                    indexed = {r["path"]: r for r in rows}
                    self.assertEqual(set(indexed), {str(root)} | {str(p) for p in root.rglob("*")})
                    summary = indexed[str(root)]
                    self.assertEqual((summary["allocated"], summary["apparent"]), (allocated, apparent))
                    for path in files:
                        self.assertEqual(indexed[str(path)]["apparent"], path.stat().st_size)
                    return status, rows
                except AssertionError as exc:
                    if time.monotonic() >= deadline:
                        self.fail(f"Index did not converge: {exc}\n{log.read_text()}")
                    time.sleep(0.02)

        try:
            initial, snapshot = check_ready()
            self.assertEqual(initial["overflows"], 0)
            # Exhaust three successive queues. Each new stream must cover
            # the next mutation, even when the whole sequence happens in
            # less than a normal reconciliation interval.
            for attempt in range(1, 4):
                proc.send_signal(signal.SIGSTOP)
                try:
                    # Wait for the actual stop before sending events. Each rename
                    # produces MOVED_FROM + MOVED_TO, which cannot coalesce.
                    pid, status = os.waitpid(proc.pid, os.WUNTRACED)
                    self.assertEqual(pid, proc.pid)
                    self.assertTrue(os.WIFSTOPPED(status))
                    for _ in range(limit // 4 + 2):
                        os.rename(left, right)
                        os.rename(right, left)

                    # These names are not in any event the watcher can consume.
                    # Only reconciliation can discover them. Keep the timer off.
                    old.unlink()
                    new = root / f"after-{attempt}"
                    new.mkdir()
                    payload = new / "payload"
                    payload.write_bytes(b"x" * 16385)
                    self.assertEqual(query("status", "--json")["generation"], initial["generation"])
                    self.assertEqual(query("--json", "-a", root), snapshot)
                finally:
                    proc.send_signal(signal.SIGCONT)

                repaired, snapshot = check_ready(after=initial["generation"])
                self.assertEqual(repaired["overflows"], attempt)
                initial = repaired
                old = payload
            # Verify the new directory has a working watch after recovery.
            payload.write_bytes(b"after repair")
            check_ready(after=repaired["generation"])
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                self.fail("watch ignored SIGTERM")
        self.assertEqual(proc.returncode, 0, log.read_text())


if __name__ == "__main__":
    unittest.main(verbosity=2)
