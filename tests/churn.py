#!/usr/bin/env python3
"""Check every indexed path against lstat after deterministic filesystem churn."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import random
import shutil
import stat
import subprocess
import tempfile
import time
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()
SEED = int(os.getenv("FLASHDU_CHURN_SEED", "8120"))


def filesystem(root):
    """Independently union inode sets at every directory, without following symlinks."""
    expected = {}

    def visit(path):
        info = path.lstat()
        directory = stat.S_ISDIR(info.st_mode)
        kind = "directory" if directory else "symlink" if stat.S_ISLNK(info.st_mode) else "file"
        entries = {(info.st_dev, info.st_ino): (info.st_blocks * 512, 0 if directory else info.st_size)}
        if directory:
            for child in path.iterdir():
                entries.update(visit(child))
        allocated, apparent = zip(*entries.values())
        expected[str(path)] = (sum(allocated), sum(apparent), len(entries), kind)
        return entries

    visit(root)
    return expected


class Churn(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="flashdu-churn-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.root = self.base / "root"
        self.root.mkdir()
        self.cmd = [BINARY, "--db", self.base / "usage.db"]
        self.log = self.base / "watch.log"

    def query(self, *args):
        result = subprocess.run(self.cmd + list(args), capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def start(self):
        with self.log.open("wb") as log:
            self.proc = subprocess.Popen(self.cmd + ["watch", self.root, "--batch-ms", "20",
                                                    "--rescan-sec", "0"], stderr=log, stdout=log)
        self.addCleanup(self.stop, self.proc)
        self.check_tree("initial scan")

    def stop(self, proc):
        if proc is not self.proc:
            return
        self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            self.fail("watch ignored SIGTERM")
        self.assertEqual(self.proc.returncode, 0, self.log.read_text())

    def check_tree(self, label):
        expected = filesystem(self.root)
        deadline = time.monotonic() + 4
        while True:
            if self.proc.poll() is not None:
                self.fail(self.log.read_text())
            try:
                status = self.query("status", "--json")
                self.assertEqual(status["state"], "ready", status)
                rows = self.query("--json", "-a", self.root)
                actual = {r["path"]: (r["allocated"], r["apparent"], r["items"], r["kind"])
                          for r in rows}
                self.assertEqual(len(rows), len(actual), "duplicate paths")
                if actual != expected:
                    differing = sorted(p for p in actual.keys() | expected.keys()
                                       if actual.get(p) != expected.get(p))
                    self.fail([(p, expected.get(p), actual.get(p)) for p in differing[:8]])
                return
            except AssertionError as exc:
                if time.monotonic() >= deadline:
                    self.fail(f"{label}: {exc}\n{self.log.read_text()}")
                time.sleep(0.02)

    def test_move_out_then_back_under_new_parent(self):
        old = self.root / "tree"
        old.mkdir()
        (old / "payload").write_bytes(b"inside")
        stage = self.base / "staging"
        stage.mkdir()
        self.start()
        # The subtree is still watched when encountered inside the new parent.
        old.rename(stage / "arrived")
        new = stage.rename(self.root / "new")
        self.check_tree("moved parent")
        (new / "arrived" / "payload").write_bytes(b"changed")
        self.check_tree("write through moved watch")

    def test_write_then_remove_hard_link(self):
        survivor = self.root / "survivor"
        survivor.write_bytes(b"old")
        alias = self.root / "alias"
        subdir = self.root / "nested"
        subdir.mkdir()
        os.link(survivor, alias)
        os.link(survivor, subdir / "second")
        self.start()
        alias.write_bytes(b"x" * 12345)
        alias.unlink()
        self.check_tree("changed through removed alias")
        (subdir / "second").write_bytes(b"last")
        shutil.rmtree(subdir)
        self.check_tree("changed through removed subtree")

    def test_seeded_batches(self):
        rng = random.Random(SEED)
        branches = [self.root / name for name in ("red", "green", "blue", "gold")]
        for i, branch in enumerate(branches):
            (branch / "tree" / "deep").mkdir(parents=True)
            (branch / "anchor").write_bytes(bytes([i]) * (100 + i))
            (branch / "loop").symlink_to(self.root)
        for branch, peer in zip(branches, branches[1:] + branches[:1]):
            os.link(peer / "anchor", branch / "tree" / "deep" / "shared")
        self.start()

        def write_batch(branch, sizes):
            # Each thread has a distinct target. Publish by replacement.
            for size in sizes:
                temp = branch / "staging"
                temp.write_bytes(b"z" * size)
                temp.replace(branch / "latest")

        with ThreadPoolExecutor(max_workers=4) as pool:
            for i in range(24):
                a, b, c, d = rng.sample(branches, 4)
                left, right = a / "tree", b / "tree"
                pending = [pool.submit(write_batch, branch, rng.sample(range(1, 12000), 4))
                           for branch in branches]
                # Exchange subtrees, preserving some cross-branch aliases.
                swap = left.rename(self.root / "swap")
                right.rename(left)
                swap.rename(right)
                if i % 3 == 0:
                    shutil.rmtree(right)
                    (right / "deep").mkdir(parents=True)
                alias = right / "deep" / "shared"
                alias.unlink(missing_ok=True)
                os.link(c / "anchor", alias)
                alias.write_bytes(b"a" * rng.randint(1, 15000))
                name = f"file-{rng.randrange(4)}"
                src = d / name
                src.write_bytes(b"d" * rng.randint(0, 7000))
                src.replace(left / "deep" / name)
                if i % 2:
                    (left / "deep" / name).unlink()
                for task in pending:
                    task.result()
                if os.getenv("FLASHDU_CHURN_CRASH") and i==SEED%24:
                    self.proc.kill()
                    self.assertEqual(self.proc.wait(5), -9)
                    r = subprocess.run([*self.cmd, "status", "--json"], capture_output=True, timeout=5)
                    self.assertEqual(r.returncode, 3, r.stderr)
                    self.assertEqual(json.loads(r.stdout)["state"], "stale")
                    (d / "offline").write_bytes(b"changed while stopped")
                    self.start()
                self.check_tree(f"seed {SEED}, batch {i}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
