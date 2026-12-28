#!/usr/bin/env python3
"""Move an indexed tree into an unvisited parent during bootstrap on Linux."""
import json
import os
import signal
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()


def count_watches(pid):
    base = Path(f"/proc/{pid}/fdinfo")
    for fd in base.iterdir():
        try:
            info = fd.read_text()
        except FileNotFoundError:
            continue
        if "inotify wd:" in info:
            return info.count("inotify wd:")
    return 0


class Bootstrap(unittest.TestCase):
    def test_move_during_scan(self):
        with tempfile.TemporaryDirectory(prefix="flashdu-startup-") as tmp:
            base = Path(tmp).resolve()
            root = base / "data"
            root.mkdir()
            for n in range(3):
                (root / str(n)).mkdir()
            early, middle, late = list(root.iterdir())  # observe actual readdir order
            moving = early / "move"
            moving.mkdir()
            payload = b"visible during bootstrap"
            (moving / "data").write_bytes(payload)
            for i in range(12000):
                (middle / str(i)).touch()
            command = [BINARY, "--db", base / "db"]
            proc = subprocess.Popen(command + ["watch", root, "--rescan-sec", "0"],
                                    stderr=subprocess.PIPE)
            try:
                # Four watches means the root, early, moving and middle are
                # indexed. The destination is not watched yet.
                deadline = time.monotonic() + 10
                while count_watches(proc.pid) < 4:
                    self.assertIsNone(proc.poll())
                    self.assertLess(time.monotonic(), deadline)
                    time.sleep(.001)
                proc.send_signal(signal.SIGSTOP)
                try:
                    os.waitpid(proc.pid, os.WUNTRACED)
                    self.assertEqual(count_watches(proc.pid), 4, "bootstrap window was missed")
                    moving.rename(late / "new")
                finally:
                    proc.send_signal(signal.SIGCONT)
                deadline = time.monotonic() + 10
                while True:
                    r = subprocess.run(command + ["status", "--json"], capture_output=True, timeout=5)
                    self.assertIn(r.returncode, (0,3), r.stderr)
                    status = json.loads(r.stdout)
                    if status["state"] == "ready":
                        break
                    self.assertIsNone(proc.poll())
                    self.assertLess(time.monotonic(), deadline, status)
                    time.sleep(.02)
                self.assertEqual(status["apparent"], len(payload), status)
                target = late / "new" / "data"
                result = subprocess.check_output(command + ["-sb", target], timeout=5)
                self.assertEqual(int(result.split(b"\t")[0]), len(payload))
            finally:
                proc.terminate()
                try:
                    proc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.communicate()
                    self.fail("watch did not stop")


if __name__ == "__main__":
    unittest.main(verbosity=2)
