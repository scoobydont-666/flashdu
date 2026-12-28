#!/usr/bin/env python3
"""Cross-check indexed search, fleet admission and immutable report export."""
import errno
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess as sp
import tempfile
import time
import unittest

BIN = Path(os.environ.get("FLASHDU", Path(__file__).resolve().parents[1] / "flashdu")).resolve()


class Intelligence(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="flashdu-tests-")
        self.addCleanup(work.cleanup)
        self.work = Path(work.name).resolve()
        self.root = self.work / "private"
        self.data = self.root / "training" / "failed-run"
        self.data.mkdir(parents=True)
        self.model = self.data / "layer1.gguf"
        self.model.write_bytes(b"abc" * 6000)
        (self.root / "normal.txt").write_text("failed training does not count as metadata")
        self.db = self.work / "index"
        self.cmd = [BIN, "--db", self.db]
        self.worker = sp.Popen([*self.cmd, "watch", self.root, "--batch-ms", "20", "--rescan-sec", "0"])
        self.addCleanup(self.stop)
        self.wait(lambda: self.run_json("status", "--json")["state"] == "ready")

    def stop(self):
        self.worker.terminate()
        self.assertEqual(self.worker.wait(timeout=5), 0)

    def wait(self, test):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            self.assertIsNone(self.worker.poll())
            try:
                if test():
                    return
            except AssertionError:
                pass
            time.sleep(.03)
        self.fail("index did not converge")

    def cli(self, *args, code=0, env=None):
        r = sp.run([*self.cmd, *args], capture_output=True, timeout=8, cwd=self.work, env=env)
        self.assertEqual(r.returncode, code, (r.stdout, r.stderr))
        return r.stdout

    def run_json(self, *args, **kw):
        return json.loads(self.cli(*args, **kw))

    def search(self, *args):
        return self.run_json("search", "--json", *args)

    def test_names_not_bodies_and_moves(self):
        before = self.search("Which failed training runs consume the most storage?")
        self.assertEqual([row["path"] for row in before], [str(self.data)])
        self.assertEqual(self.search("model weights")[0]["path"], str(self.model))
        self.assertEqual(self.search("model", "--min-bytes", "50000"), [])
        self.assertEqual(self.search("model", "--scope", self.root / "other"), [])
        self.cli("search", "model", "--scope", self.work, code=1)
        new = self.data.rename(self.data.with_name("healthy"))
        self.wait(lambda: not self.search("failed"))
        self.assertEqual(self.search("model")[0]["path"], str(new / self.model.name))
        (new / self.model.name).rename(new / "results.parquet")
        self.wait(lambda: not self.search("weights") and self.search("datasets"))
        (new / "results.parquet").unlink()
        self.wait(lambda: not self.search("datasets"))
        with sqlite3.connect(self.db) as db:
            self.assertEqual(db.execute("PRAGMA quick_check").fetchall(), [("ok",)])

    def test_unicode_search_and_threshold(self):
        name = self.root / "tall—model📈"
        name.touch()
        self.wait(lambda: len(self.search(name.name)) == 1)
        self.assertEqual(self.search(name.name, "--min-bytes", "1"), [])
        self.cli("report", "--node=-bad", code=1)

    def test_local_cosine_expansion(self):
        emb = self.work / "word.vec"
        emb.write_text("3 2\nparameters 1 0\ngguf 1 0.02\ntxt 0 1\n")
        self.assertEqual(self.search("parameters"), [])
        hit, = self.search("parameters", "--vectors", emb)
        self.assertEqual(hit["path"], str(self.model))
        self.assertIn("parameters=gguf", hit["matched"])
        emb.write_text("1 2\nparameters 0 0\n")
        self.cli("search", "parameters", "--vectors", emb, code=1)
        self.cli("search", "model", "--vectors", self.work / "missing", code=1)

    def test_vector_loading_uses_fresh_snapshot(self):
        # Hold the first input open while the watcher commits a rename.
        # The second pass sees a regular file, so no timing assumption is needed.
        pipe = self.work / "vectors"
        os.mkfifo(pipe)
        value = b"2 2\nparameters 1 0\ngguf 1 0.02\n"
        p = sp.Popen([*self.cmd, "search", "parameters", "--vectors", pipe,
                      "--require-live", "--json"], stdout=sp.PIPE, stderr=sp.PIPE)
        try:
            def connect():
                try:
                    self.fd = os.open(pipe, os.O_WRONLY | os.O_NONBLOCK)
                    return True
                except OSError as err:
                    if err.errno != errno.ENXIO:
                        raise
                    return False
            self.wait(connect)
            with os.fdopen(self.fd, "wb") as writer:
                pipe.unlink()
                pipe.write_bytes(value)
                self.model.rename(self.model.with_suffix(".txt"))
                self.wait(lambda: not self.search("weights"))
                writer.write(value)
            out, err = p.communicate(timeout=5)
            self.assertEqual(p.returncode, 0, err)
            self.assertEqual(json.loads(out), [])
        finally:
            if p.poll() is None:
                p.kill()
            p.communicate()

    def test_aggregate_only_fresh_valid_unique_reports(self):
        r = self.run_json("report", "--node", "alpha")
        self.assertNotIn(str(self.root), json.dumps(r))
        a, b = self.work / "a", self.work / "b"
        a.write_text(json.dumps(r))
        b.write_text(json.dumps(dict(r, node="beta")))
        f = self.run_json("fleet", a, b)
        self.assertEqual((f["online"], f["allocated"]), (2, 2*r["allocated"]))
        self.assertTrue(f["complete"])
        f = self.run_json("fleet", a, a, code=2)
        self.assertFalse(f["complete"])
        self.assertEqual(f["allocated"], 0)
        b.write_text(json.dumps(dict(r, generation=42, allocated=16500)))
        for pair in [(a,b), (b,a)]:
            self.assertEqual(self.run_json("fleet", *pair, code=2)["online"], 0)
        for delta in (dict(state="stale"), dict(at_ms=1), dict(errors=1), dict(heartbeat=0),
                      dict(allocated=-1), dict(allocated=True), dict(items=2**64), dict(extra="private"), dict(total_bytes=None), dict(available_bytes=None)):
            b.write_text(json.dumps(dict(r, node="beta") | delta))
            partial = self.run_json("fleet", a, b, code=2)
            self.assertEqual(partial["online"], 1)
        b.write_text('{"schema":"flashdu/v1","schema":1}')
        self.assertEqual(self.run_json("fleet", b, code=2)["online"], 0)
        self.cli("report", "--node", "bad/name", code=1)
        self.cli("fleet", "--host", "-oTest", code=1)

    def test_transport_arguments(self):
        shim = self.work / "ssh"
        shim.write_text('#!/bin/sh\nprintf "%s\\n" "$@" >argv\ncat report.json\n')
        shim.chmod(0o700)
        (self.work/"report.json").write_bytes(self.cli("report", "--node", "node-a"))
        env = dict(os.environ, PATH=str(self.work)+":"+os.environ["PATH"])
        self.assertEqual(self.run_json("fleet", "--host", "node-a", env=env)["online"], 1)
        args = (self.work / "argv").read_text().splitlines()
        self.assertIn("-oStrictHostKeyChecking=yes", args)
        self.assertEqual(args[-3:], ["--", "node-a", "flashdu report"])

    def test_committed_export(self):
        def git(*args):
            return sp.check_output(["git", *args], cwd=self.work, stderr=sp.DEVNULL).decode().strip()

        report = self.work / "sample.json"
        original = self.cli("report", "--node", "alpha")
        report.write_bytes(original)
        git("init", "-q")
        git("add", "sample.json")
        git("-c", "user.name=Fixture", "-c", "user.email=test@example.invalid", "commit", "-qm", "sample")
        head = git("rev-parse", "HEAD")
        report.write_text("uncommitted changes")
        args = ["hive", "--repo", "observations", "--commit", head, "sample.json"]
        graph = self.run_json(*args)
        self.assertEqual(graph["schema_version"], "hive-graph/v1")
        self.assertEqual(graph["commit_sha"], head)
        entity, = graph["deltas"]
        self.assertEqual(entity["body_sha256"], hashlib.sha256(original).hexdigest())
        self.assertEqual(entity["name"], "alpha")
        self.assertIn(entity["id"]+"@"+head, entity["evidence_uri"])
        self.assertEqual(graph, self.run_json(*args))
        self.cli("hive", "--repo", "test", "--commit", "HEAD", "sample.json", code=1)
        self.cli(*args[:-1], "../sample.json", code=1)
        self.cli(*args[:-1], "missing.json", code=1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
