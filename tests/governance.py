#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Mock gh at the subprocess boundary. These tests never contact GitHub."""
import contextlib
import io
import json
from pathlib import Path
import runpy
import subprocess
import sys
import unittest
from unittest.mock import patch

MAIN = runpy.run_path(str(Path(__file__).resolve().parents[1] / "admin/protect-main.py"))["main"]
BASE = "repos/scoobydont-666/flashdu"


class Governance(unittest.TestCase):
    def setUp(self):
        self.user = {"login": "scoobydont-666", "id": 262070388}
        self.repo = {"id": 1514936639, "full_name": "scoobydont-666/Flashdu", "owner": self.user.copy(),
                     "default_branch": "main", "visibility": "public", "private": False,
                     "archived": False, "permissions": {"admin": True}}
        self.rules = {}
        self.calls = []
        self.extra = []
        self.classic = self.rejected = self.hide = False

    def gh(self, argv, **kwargs):
        self.assertEqual(argv[:4], ["gh", "api", "--hostname", "github.com"])
        method = argv[argv.index("--method") + 1]
        path = argv[-3] if method == "POST" else argv[-1]
        self.calls.append((method, path))

        def reply(value, error=""):
            return subprocess.CompletedProcess(argv, int(bool(error)), json.dumps(value), error)

        if method == "POST":
            self.assertEqual(path, BASE + "/rulesets")
            self.assertEqual(argv[-2:], ["--input", "-"])
            data = json.loads(kwargs["input"])
            if self.rejected and data["bypass_actors"]:
                return reply({}, "gh: invalid actor (HTTP 422)")
            rid = len(self.rules) + 10
            self.rules[rid] = dict(data, source_type="Repository", source=self.repo["full_name"], id=rid)
            return reply(self.rules[rid])
        self.assertEqual(method, "GET")
        if path == "user":
            return reply(self.user)
        if path == BASE:
            return reply(self.repo)
        if path == BASE + "/branches/main/protection":
            return reply({}) if self.classic else reply({}, "gh: Branch not protected (HTTP 404)")
        if path.startswith(BASE + "/rulesets?"):
            return reply([{"name": "unrelated tags", "id": 100}] + list(self.rules.values()))
        if path.startswith(BASE + "/rulesets/"):
            return reply(self.rules[int(path.rsplit("/", 1)[-1])])
        if path.startswith(BASE + "/rules/branches/main?"):
            return reply([] if self.hide else self.extra +
                         [{"ruleset_id": rid, "type": rule["type"]} for rid, policy in self.rules.items()
                          for rule in policy["rules"]])
        self.fail(f"Unexpected request {path}")

    def invoke(self, *args, expect=0):
        out = io.StringIO()
        with patch.object(sys, "argv", ["protect-main.py", *args]), patch.object(subprocess, "run", self.gh), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            self.assertEqual(MAIN(), expect, out.getvalue())
        return out.getvalue()

    def test_offline_default_verify_and_idempotent_apply(self):
        self.assertEqual(len(json.loads(self.invoke())), 2)
        self.assertEqual(self.calls, [])
        self.invoke("--verify", expect=1)
        self.assertFalse(self.rules)
        self.invoke("--apply")
        self.assertEqual(len(self.rules), 2)
        gate, owner = self.rules.values()
        for policy in (gate, owner):
            self.assertEqual(policy["enforcement"], "active")
            self.assertEqual(policy["target"], "branch")
            self.assertEqual(policy["conditions"], {"ref_name": {"include": ["refs/heads/main"], "exclude": []}})
        self.assertEqual(gate["bypass_actors"], [])
        checks = {r["type"]: r.get("parameters") for r in gate["rules"]}
        self.assertEqual(set(checks), {"deletion", "non_fast_forward", "pull_request", "required_status_checks"})
        self.assertEqual(checks["pull_request"], {
            "required_approving_review_count": 1, "dismiss_stale_reviews_on_push": True,
            "require_last_push_approval": True, "required_review_thread_resolution": True,
            "require_code_owner_review": False})
        self.assertEqual(checks["required_status_checks"], {
            "strict_required_status_checks_policy": True,
            "required_status_checks": [{"context": "Build and test", "integration_id": 15368}]})
        self.assertEqual(owner["rules"], [{"type": "update", "parameters": {"update_allows_fetch_and_merge": False}}])
        self.assertEqual(owner["bypass_actors"], [{"actor_id": 262070388, "actor_type": "User",
                                                  "bypass_mode": "pull_request"}])
        self.calls.clear()
        self.invoke("--verify")
        self.invoke("--apply")
        self.assertTrue(all(method == "GET" for method, _ in self.calls))

    def test_changed_identity_or_visibility(self):
        for key, value in [("id", 1), ("private", True), ("owner", {"login": "scoobydont-666", "id": 1})]:
            with patch.dict(self.repo, {key: value}):
                self.invoke("--apply", expect=1)
        self.user["login"] = "wrong"
        self.invoke("--apply", expect=1)
        self.assertFalse(self.rules)

    def test_conflicting_protections(self):
        self.classic = True
        self.invoke("--apply", expect=1)
        self.classic = False
        self.extra.append({"ruleset_id": 999, "type": "update"})
        self.invoke("--apply", expect=1)
        self.assertFalse(self.rules)

    def test_owner_managed_set_is_preserved_and_never_sufficient(self):
        existing = {"id": 30694366, "name": "main", "source_type": "Repository",
                    "source": self.repo["full_name"], "target": "branch", "enforcement": "active",
                    "conditions": {"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
                    "current_user_can_bypass": "always",
                    "bypass_actors": [{"actor_type": "RepositoryRole", "actor_id": 5, "bypass_mode": "always"}],
                    "rules": [{"type": name} for name in
                              ["creation", "update", "pull_request", "non_fast_forward", "deletion", "code_quality"]]}
        self.rules[existing["id"]] = existing
        self.invoke("--verify", expect=1)
        with patch.dict(existing, {"current_user_can_bypass": "never"}):
            self.invoke("--apply", expect=1)
        with patch.dict(existing, {"name": "changed"}):
            self.invoke("--apply", expect=1)
        self.assertEqual(len(self.rules), 1)
        original = json.dumps(existing)
        self.invoke("--apply")
        self.assertEqual(len(self.rules), 3)
        self.assertEqual(json.dumps(self.rules[existing["id"]]), original)
        self.assertEqual(sum(method == "POST" for method, _ in self.calls), 2)
        self.invoke("--verify")
        # A broader bypass of the independent review gate must never pass.
        self.rules[11]["bypass_actors"] = existing["bypass_actors"]
        self.invoke("--verify", expect=1)

    def test_update_parameters_and_owner_only_actor(self):
        self.invoke("--apply")
        rule = self.rules[11]["rules"][0]
        rule.pop("parameters")
        self.invoke("--verify")
        rule["parameters"] = {"update_allows_fetch_and_merge": True}
        self.invoke("--verify", expect=1)
        self.rules[11]["bypass_actors"][0]["bypass_mode"] = "always"
        rule["parameters"] = {"update_allows_fetch_and_merge": False}
        self.invoke("--verify", expect=1)

    def test_actor_rejected_and_resume(self):
        self.rejected = True
        result = self.invoke("--apply", expect=1)
        self.assertIn("Flashdu main review and CI", result.split("Last verified sets:")[-1])
        self.assertEqual(len(self.rules), 1)
        self.assertEqual(sum(method == "POST" for method, _ in self.calls), 2)
        self.rejected = False
        self.invoke("--apply")
        self.assertEqual(len(self.rules), 2)

    def test_readback_failure_and_drift_stop_before_next_write(self):
        self.hide = True
        self.invoke("--apply", expect=1)
        self.assertEqual(len(self.rules), 1)
        self.hide = False
        self.rules[10]["rules"][1]["parameters"]["required_status_checks"][0]["integration_id"] = 0
        self.invoke("--apply", expect=1)
        self.assertEqual(len(self.rules), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
