#!/usr/bin/env python3
"""Check capability reporting, fallback, alias visibility and fanotify record handling."""

import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import tempfile
import time
import unittest

PROJECT = Path(__file__).resolve().parents[1]
BINARY = Path(os.environ.get("FLASHDU", PROJECT / "flashdu")).resolve()


class KernelTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="flashdu-kernel-")
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name).resolve()
        self.root = self.base / "data"
        self.root.mkdir()
        self.db = self.base / "index.db"
        self.command = [BINARY, "--db", self.db]
        self.log = self.base / "watch.log"

    def result(self, *args):
        r = subprocess.run(self.command + list(args), capture_output=True, timeout=5)
        self.assertIn(r.returncode, (0,3) if args[0]=="status" else (0,), r.stderr)
        return json.loads(r.stdout)

    def test_probe(self):
        report = self.result("kernel", self.root, "--json")
        for flag, prefix in (("inotify", "inotify"), ("fanotify_mount", "fanotify"),
                             ("fanotify_filesystem", "fanotify_fs"), ("ebpf_map", "ebpf")):
            self.assertIsInstance(report[flag], bool)
            self.assertIsInstance(report[prefix + "_errno"], int)
            self.assertEqual(report[flag], report[prefix + "_errno"] == 0, report)
            self.assertTrue(report[prefix + "_stage"])
        env = dict(os.environ)
        for key in ("FLASHDU_DB", "XDG_CACHE_HOME", "HOME"):
            env.pop(key, None)
        plain = subprocess.check_output([BINARY, "kernel"], cwd=self.root, timeout=5, env=env)
        self.assertIn(b"fanotify", plain)
        for bad in ([self.base / "missing"], [self.root, self.root]):
            r = subprocess.run(self.command + ["kernel", *bad], timeout=5, capture_output=True)
            self.assertGreater(r.returncode, 0, r.stderr)
        self.assertFalse(self.db.exists())
        self.assertEqual(list(self.root.iterdir()), [])

    def start(self, *extra):
        with self.log.open("ab") as log:
            self.proc = subprocess.Popen(self.command + ["watch", self.root, "--batch-ms", "20",
                                                         "--rescan-sec", "0", *extra],
                                         stdout=log, stderr=log)
        self.addCleanup(self.stop)
        return self.wait_for()

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            self.fail("watch failed to stop")
        self.assertEqual(self.proc.returncode, 0, self.log.read_text())
        self.assertEqual(self.result("status", "--json")["fanotify_active"], 0)

    def wait_for(self, *paths, require_hint=False):
        deadline = time.monotonic() + 5
        while True:
            self.assertIsNone(self.proc.poll(), self.log.read_text())
            try:
                status = self.result("status", "--json")
                self.assertEqual(status["state"], "ready", status)
                if require_hint:
                    self.assertEqual(status["fanotify_active"], 1, status)
                    self.assertGreater(status["fanotify_hits"], 0, status)
                # Only regular files with one name inside this fixture.
                files = list(self.root.iterdir())
                self.assertEqual(status["apparent"], sum(p.stat().st_size for p in files))
                self.assertEqual(status["allocated"],
                                 sum(p.stat().st_blocks * 512 for p in [self.root, *files]))
                for path in paths:
                    row, = self.result("-s", "--json", path)
                    st = path.stat()
                    self.assertEqual((row["allocated"], row["apparent"]),
                                     (st.st_blocks * 512, st.st_size))
                return status
            except AssertionError as exc:
                if time.monotonic() >= deadline:
                    self.fail(f"Index did not converge: {exc}\n{self.log.read_text()}")
                time.sleep(0.03)

    def test_default_inotify_only(self):
        info = self.start()
        self.assertEqual(info["fanotify_active"], 0)
        self.assertEqual(info["fanotify_errno"], 0)
        path = self.root / "changed"
        path.write_bytes(b"x" * 8193)
        self.wait_for(path)

    def test_requested_mode(self):
        inside, alias = self.root / "inside", self.base / "alias"
        inside.write_bytes(b"before")
        os.link(inside, alias)
        report = self.result("kernel", self.root, "--json")
        info = self.start("--fanotify")
        self.assertEqual(info["fanotify_active"], int(report["fanotify_mount"]), info)
        self.assertEqual(info["fanotify_errno"] == 0, report["fanotify_mount"], info)
        self.assertEqual(info["fanotify_overflows"], 0)
        # No scanner timer, no change under the root, no feedback from readers.
        for i in range(6):
            (self.base / "unrelated").write_bytes(b"unrelated" * i)
            self.result("--json", "-s", self.root)
            time.sleep(0.02)
        self.assertEqual(self.wait_for()["generation"], info["generation"])
        alias.write_bytes(b"after" * 4097)
        if report["fanotify_mount"]:
            # This call may only pass with the supplemental write stream.
            changed = self.wait_for(inside, require_hint=True)
            self.assertGreaterEqual(changed["fanotify_events"], changed["fanotify_hits"])
        else:
            # No privileges assumed. A manual reconciliation still covers an
            # out-of-tree alias even when the periodic walk is disabled.
            self.assertIn("fanotify disabled", self.log.read_text())
            self.proc.send_signal(signal.SIGHUP)
            self.wait_for(inside)
        # The inotify path must continue to handle ordinary changes either way.
        replacement = self.root / "new"
        replacement.write_bytes(b"fresh")
        self.wait_for(inside, replacement)

    def test_filesystem_watch(self):
        probe = self.result("kernel", self.root, "--json")
        active = probe["fanotify_filesystem"]
        if os.environ.get("FLASHDU_REQUIRE_FS_MARK"):
            self.assertTrue(active, probe)
        info = self.start("--fanotify-fs")
        self.assertEqual(info["fanotify_fs_active"], int(active), info)
        self.assertEqual(info["fanotify_fs_errno"] == 0, active, info)
        self.assertEqual(info["watches"], int(not active), info)
        if not active:
            self.assertIn("switching to inotify", self.log.read_text())

        def converged(size, items, directories):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                data = self.result("status", "--json")
                if (data["state"], data["apparent"], data["items"]) == ("ready", size, items):
                    self.assertEqual(data["fanotify_fs_active"], int(active), data)
                    self.assertEqual(data["fanotify_fs_directories"], directories if active else 0)
                    self.assertEqual(data["watches"], 0 if active else directories)
                    if active:
                        self.assertGreater(data["fanotify_fs_hits"], 0)
                    return
                time.sleep(.03)
            self.fail(f"Filesystem watcher did not converge: {data} {self.log.read_text()}")

        child = self.root / "child"
        child.mkdir()
        (child / "leaf").write_bytes(b"initial")
        converged(7, 3, 2)
        child = child.rename(self.root / "renamed")
        (child / "leaf").write_bytes(b"new")
        converged(3, 3, 2)
        (child / "leaf").write_bytes(b"changed")
        converged(7, 3, 2)
        (child / "leaf").unlink()
        child.rmdir()
        converged(0, 1, 1)

    def test_filesystem_records(self):
        fixture = self.base / "fs-records"
        command = shlex.split(os.environ.get("CXX", "c++")) + [
            "-std=c++17", "-D_FILE_OFFSET_BITS=64", "-I", "src",
            "tests/fs_events.cpp", "src/fs_events.cpp", "src/db.cpp",
            "-Wl,--wrap=fanotify_init,--wrap=fanotify_mark,--wrap=name_to_handle_at",
            "-l:libsqlite3.so.0", "-o", fixture]
        if "ASAN_OPTIONS" in os.environ:
            command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
        subprocess.run(command, check=True, cwd=PROJECT, timeout=120)
        subprocess.run([fixture, self.root], check=True, timeout=5, capture_output=True)

    def test_record_handling_without_privileges(self):
        inside = self.root / "inside"
        outside = self.base / "outside"
        inside.touch()
        outside.touch()
        fixture = self.base / "records"
        compile_cmd = shlex.split(os.environ.get("CXX", "c++")) + [
            "-std=c++17", "-D_FILE_OFFSET_BITS=64", "-I", "src",
            "extras/kernel/records.cpp", "src/kernel.cpp", "src/fs_events.cpp", "src/db.cpp",
            "-Wl,--wrap=fanotify_init,--wrap=fanotify_mark", "-l:libsqlite3.so.0", "-o", fixture]
        subprocess.run(compile_cmd, check=True, cwd=PROJECT, timeout=120)
        test = subprocess.run([fixture, self.root, inside, outside], capture_output=True, timeout=5)
        self.assertEqual(test.returncode, 0, test.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
