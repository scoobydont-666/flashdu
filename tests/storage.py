#!/usr/bin/env python3
"""Check read-only storage reports against real file identities and link counts."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

BINARY = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()


class Storage(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="flashdu-storage-")
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.root = self.base / "data"
        self.root.mkdir()
        self.db = self.base / "test.db"

    def invoke(self, *args, code=0):
        proc = subprocess.run([BINARY, "--db", self.db, *args], capture_output=True, timeout=10)
        self.assertEqual(proc.returncode, code, (args, proc.stdout, proc.stderr))
        return proc

    def scan(self):
        self.invoke("scan", self.root)

    def report(self, *args, code=0):
        result = json.loads(self.invoke(*args, "--json", code=code).stdout)
        self.assertEqual(result["complete"], code == 0, result)
        return result

    def test_distinct_inodes_are_hashed_once_across_overlapping_selections(self):
        sub = self.root / "nested"
        sub.mkdir()
        data = bytes(range(256)) * 2051
        first = sub / "file"
        first.write_bytes(data)
        os.link(first, self.root / "alias")
        # Distinct files of the same size, but only two matching contents.
        copy = self.root / "copy"
        copy.write_bytes(data)
        other = self.root / "same size"
        other.write_bytes(data[:-1] + b"!")
        (self.root / "unique size").write_bytes(b"unique")
        (self.root / "link").symlink_to(first)
        (self.root / "loop").symlink_to(self.root)
        self.scan()
        before = self.db.read_bytes()
        report = self.report("duplicates", self.root, sub, first, copy, "--min-bytes", str(len(data)))
        self.assertEqual(report["hashed_files"], 3)
        self.assertEqual(report["redundant_apparent_bytes"], len(data))
        group, = report["groups"]
        self.assertEqual(group["sha256"], hashlib.sha256(data).hexdigest())
        self.assertEqual(group["copies"], 2)
        self.assertEqual({f["file_id"] for f in group["files"]},
                         {f"{p.stat().st_dev}:{p.stat().st_ino}" for p in (first, copy)})
        only_aliases = self.report("duplicates", first, self.root / "alias")
        self.assertEqual((only_aliases["groups"], only_aliases["hashed_files"]), ([], 0))
        self.assertEqual(self.report("duplicates", "--min-bytes", str(len(data) + 1))["groups"], [])
        self.assertEqual(self.db.read_bytes(), before)
        self.assertEqual(first.read_bytes(), data)
        self.assertEqual(first.stat().st_nlink, 2)
        # Change the contents without changing size. No digest is reused.
        copy.write_bytes(b"z" * len(data))
        self.assertEqual(self.report("duplicates")["groups"], [])

    def test_link_accounting_uses_the_live_count_even_for_unindexed_names(self):
        directory = self.root / "group"
        directory.mkdir()
        a = directory / "a"
        b = self.root / "b"
        outside = self.base / "outside"
        a.write_bytes(b"x" * 16384)
        os.link(a, b)
        sparse = directory / "hole"
        with sparse.open("wb") as f:
            f.truncate(8 * 1024 * 1024 + 1)
        self.scan()
        blocks = a.stat().st_blocks * 512
        holes = sparse.stat().st_blocks * 512
        single = self.report("reclaim", directory, a)
        self.assertEqual(single["shared_bytes"], blocks)
        self.assertEqual(single["reclaimable_bytes"], holes)
        all_names = self.report("reclaim", directory, b, b, "-a")
        self.assertEqual((all_names["files"], all_names["names"]), (2, 3))
        self.assertEqual(all_names["allocated_bytes"], blocks + holes)
        self.assertEqual(all_names["reclaimable_bytes"], blocks + holes)
        self.assertEqual(all_names["outside_links"], 0)
        os.link(b, outside)
        partial = self.report("reclaim", "-a")
        self.assertEqual(partial["reclaimable_bytes"], holes)
        self.assertEqual(partial["shared_files"], 1)
        self.assertEqual(partial["outside_links"], 1)
        linked, = [row for row in partial["details"] if row["links"] == 3]
        self.assertEqual(linked["selected_links"], 2)
        outside.unlink()
        self.assertEqual(self.report("reclaim")["shared_bytes"], 0)

    def test_symlink_replacement_to_the_same_inode_is_rejected(self):
        # A naive stat follows the link and sees exactly the expected inode.
        sub = self.root / "sub"
        sub.mkdir()
        a = sub / "a"
        b = self.root / "b"
        a.write_bytes(b"match")
        b.write_bytes(b"match")
        self.scan()
        moved = sub.rename(self.base / "moved")
        sub.symlink_to(moved, target_is_directory=True)
        skip = self.report("duplicates", code=2)
        self.assertEqual((skip["groups"], skip["skipped"]), ([], 1))
        self.assertEqual(self.report("reclaim", code=2)["files"], 1)
        sub.unlink()
        moved.rename(sub)
        a.rename(self.base / "original")
        a.symlink_to(self.base / "original")
        self.assertEqual(self.report("duplicates", code=2)["groups"], [])
        self.assertEqual(self.report("reclaim", a, code=2)["reclaimable_bytes"], 0)

    def test_decline_out_of_scope_paths_and_unverifiable_old_candidates(self):
        a = self.root / "a"
        b = self.root / "b"
        a.write_bytes(b"same")
        b.write_bytes(b"same")
        (self.root / "link").symlink_to(a)
        self.scan()
        for command in ("duplicates", "reclaim"):
            for target in (self.base / "data2", self.root / "absent", self.root / "link"):
                self.invoke(command, target, code=1)
            self.invoke(command, "--require-live", code=1)
        a.write_bytes(b"different size")
        self.assertEqual(self.report("duplicates", code=2)["skipped"], 1)
        self.assertEqual(self.report("reclaim", code=2)["skipped"], 1)
        b.unlink()
        os.mkfifo(b)
        self.assertEqual(self.report("duplicates", code=2)["groups"], [])
        self.root.rename(self.base / "old")
        self.root.mkdir()
        self.invoke("reclaim", code=1)

    def test_empty_files_special_files_and_raw_names(self):
        raw = self.root / os.fsdecode(b'odd\n"\\\xff')
        raw.touch()
        (self.root / "two").touch()
        os.mkfifo(self.root / "pipe")
        (self.root / "sym").symlink_to(raw)
        self.scan()
        self.assertFalse(self.report("duplicates")["groups"])
        group, = self.report("duplicates", "--min-bytes", "0")["groups"]
        self.assertEqual(group["sha256"], hashlib.sha256(b"").hexdigest())
        self.assertEqual(group["copies"], 2)
        entry, = [f for f in group["files"] if "path_hex" in f]
        self.assertEqual(bytes.fromhex(entry["path_hex"]), os.fsencode(raw))
        self.assertEqual(self.report("reclaim")["files"], 2)

    def test_conservative_estimate_when_an_indexed_name_disappears(self):
        first = self.root / "a"
        second = self.root / "b"
        first.write_bytes(b"keep")
        os.link(first, second)
        independent = self.root / "c"
        independent.write_bytes(b"keep")
        self.scan()
        first.unlink()
        report = self.report("reclaim", code=2)
        self.assertEqual(report["skipped"], 1)
        self.assertEqual(report["files"], 1)
        self.assertEqual(report["reclaimable_bytes"], independent.stat().st_blocks * 512)
        # Duplicate detection may still read a valid representative of the
        # same identity, but cannot count the absent name as another copy.
        group, = self.report("duplicates")["groups"]
        self.assertEqual({f["path"] for f in group["files"]}, {str(second), str(independent)})

    def test_multiple_groups_per_size_and_distinct_size_filter(self):
        for i, data in enumerate((b"first", b"other", b"longer")):
            for j in range(3):
                (self.root / f"{i}.{j}").write_bytes(data)
        (self.root / "different length").write_bytes(b"single")
        (self.root / "unique size").write_bytes(b"one")
        self.scan()
        report = self.report("duplicates")
        self.assertEqual(report["hashed_files"], 10)
        self.assertEqual(report["group_count"], 3)
        self.assertEqual([g["size"] for g in report["groups"]], [6, 5, 5])
        self.assertEqual([g["copies"] for g in report["groups"]], [3, 3, 3])
        self.assertEqual(report["redundant_apparent_bytes"], 32)

    def test_large_byte_filter_and_text_rendering(self):
        for suffix in ("a", "b"):
            (self.root / suffix).write_bytes(b"duplicate")
        self.scan()
        self.assertEqual(self.report("duplicates", "--min-bytes", "4294967296")["hashed_files"], 0)
        self.invoke("duplicates", "--min-bytes", "-1", code=1)
        self.assertIn(hashlib.sha256(b"duplicate").hexdigest().encode(), self.invoke("duplicates").stdout)
        self.assertIn(b"estimated reclaimable bytes", self.invoke("reclaim").stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
