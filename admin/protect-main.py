#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Create missing Flashdu rulesets, never edit existing protections."""
import argparse
import json
import subprocess
import sys

OWNER, USER_ID = "scoobydont-666", 262070388
REPO, REPO_ID = OWNER + "/flashdu", 1514936639
BASE = "repos/" + REPO
SETS = BASE + "/rulesets"
EXISTING_MAIN = 30694366  # Owner-managed independently. Never count this as either safeguard.
CLASSIC = BASE + "/branches/main/protection"
CHECK = {"context": "Build and test", "integration_id": 15368}


def policy(name, rules, actors):
    return {"name": name, "target": "branch", "enforcement": "active",
            "conditions": {"ref_name": {"include": ["refs/heads/main"], "exclude": []}},
            "rules": rules, "bypass_actors": actors}


# The owner exception applies only to updates. Review and CI bind everyone.
POLICIES = [
    policy("Flashdu main review and CI", [
        {"type": "pull_request", "parameters": {
            "required_approving_review_count": 1, "dismiss_stale_reviews_on_push": True,
            "require_last_push_approval": True, "required_review_thread_resolution": True,
            "require_code_owner_review": False}},
        {"type": "required_status_checks", "parameters": {
            "strict_required_status_checks_policy": True, "required_status_checks": [CHECK]}},
        {"type": "deletion"}, {"type": "non_fast_forward"}], []),
    policy("Flashdu main owner merges", [
        {"type": "update", "parameters": {"update_allows_fetch_and_merge": False}}],
        [{"actor_type": "User", "actor_id": USER_ID, "bypass_mode": "pull_request"}]),
]


def require(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def api(path, payload=None):
    method = "GET" if payload is None else "POST"
    cmd = ["gh", "api", "--hostname", "github.com", "--method", method,
           "-H", "Accept: application/vnd.github+json", "-H", "X-GitHub-Api-Version: 2026-03-10", path]
    if payload is not None:
        require(path == SETS and payload in POLICIES, "Unexpected write request")
        cmd += ["--input", "-"]
    r = subprocess.run(cmd, text=True, capture_output=True, timeout=45,
                       input=None if payload is None else json.dumps(payload))
    if r.returncode:
        if path == CLASSIC and "HTTP 404" in r.stderr and "Branch not protected" in r.stderr + r.stdout:
            return None
        if payload == POLICIES[1] and "HTTP 422" in r.stderr:
            raise RuntimeError("GitHub rejected the owner-only ruleset (422). No broader bypass requested.")
        raise RuntimeError(f"gh {method} {path} failed. Inspect GitHub before retrying.")
    return json.loads(r.stdout)


def pages(path):
    page = 1
    while True:
        rows = api(f"{path}?per_page=100&page={page}")
        require(isinstance(rows, list), "Malformed rules list")
        yield from rows
        if len(rows) < 100:
            break
        page += 1


def is_owner(user):
    return user["login"].lower() == OWNER and user["id"] == USER_ID


def check_detail(actual, wanted):
    name = wanted["name"]
    require(actual["source_type"] == "Repository" and actual["source"].lower() == REPO,
            f"Unexpected ruleset source for {name}")
    for field in ("name", "target", "enforcement", "conditions", "bypass_actors"):
        require(actual.get(field) == wanted[field], f"Check {field} for {name}")
    rules = {rule["type"]: rule.get("parameters", {}) for rule in actual["rules"]}
    require(len(rules) == len(actual["rules"]) == len(wanted["rules"]), f"Rule conflict in {name}")
    for rule in wanted["rules"]:
        params = rules[rule["type"]]
        for key, value in rule.get("parameters", {}).items():
            # GitHub may omit the upstream-sync parameter on non-forks.
            if key == "update_allows_fetch_and_merge" and key not in params:
                continue
            require(params.get(key) == value, f"Check {key} for {name}")


def inspect():
    require(is_owner(api("user")), "Authenticate gh as the repository owner")
    repo = api(BASE)
    require(repo["full_name"].lower() == REPO and repo["id"] == REPO_ID and is_owner(repo["owner"])
            and repo["private"] is False and repo["visibility"] == "public"
            and repo["default_branch"] == "main" and repo["permissions"]["admin"] is True
            and not repo["archived"], "Repository identity, visibility or permissions changed")
    require(api(CLASSIC) is None, "Inspect existing classic protection on main")
    found, expected = {}, []
    owner_set = False
    for row in pages(SETS):
        if row["id"] == EXISTING_MAIN:
            # Preserve the owner's independent policy. Bypasses in it do not
            # bypass either new ruleset. Still require its update gate to
            # permit this owner to merge a reviewed PR, or stop for inspection.
            detail = api(f"{SETS}/{EXISTING_MAIN}")
            require(not owner_set and detail["id"] == EXISTING_MAIN
                    and detail["source_type"] == "Repository" and detail["source"].lower() == REPO
                    and detail["name"] == "main" and detail["target"] == "branch"
                    and detail["enforcement"] == "active"
                    and detail["conditions"] == {"ref_name": {"include": ["~DEFAULT_BRANCH"], "exclude": []}},
                    "Inspect the existing main ruleset before layering policy")
            owner_set = True
            types = [rule["type"] for rule in detail["rules"]]
            if "update" in types:
                require(detail.get("current_user_can_bypass") in ("always", "pull_requests_only", "pull_request"),
                        "Existing update rule may prevent the owner merging a reviewed PR")
            expected.extend((EXISTING_MAIN, t) for t in types)
            print("Preserving the owner-managed main ruleset. Its exceptions do not satisfy verification.",
                  file=sys.stderr)
            continue
        for wanted in POLICIES:
            name = wanted["name"]
            if row["name"].casefold() != name.casefold():
                continue
            rid = row["id"]
            require(type(rid) is int and rid > 0 and name not in found, "Ambiguous ruleset identity")
            detail = api(f"{SETS}/{rid}")
            require(detail["id"] == rid, "Ruleset ID mismatch")
            check_detail(detail, wanted)
            found[name] = rid
            expected.extend((rid, r["type"]) for r in wanted["rules"])
    active = [(r["ruleset_id"], r["type"]) for r in pages(BASE + "/rules/branches/main")]
    require(sorted(active) == sorted(expected), "Unexpected or missing active rules on main")
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--verify", action="store_true", help="read active GitHub rules without writes")
    mode.add_argument("--apply", action="store_true", help="create missing rulesets and verify")
    args = parser.parse_args()
    if not (args.verify or args.apply):
        print(json.dumps(POLICIES, indent=2))
        return 0
    verified = {}
    try:
        verified = inspect()
        for rule in POLICIES:
            name = rule["name"]
            if name in verified:
                continue
            require(args.apply, f"Missing {name}")
            print(f"Creating {name}", flush=True)
            created = api(SETS, rule)
            fresh = inspect()
            require(fresh.get(name) == created["id"] and name in fresh and verified.items() <= fresh.items(),
                    "Ruleset changed during readback")
            verified = fresh
    except (RuntimeError, ValueError, TypeError, KeyError, AttributeError, OSError,
            subprocess.TimeoutExpired) as exc:
        print(f"Protection incomplete or unverified. {exc}\nLast verified sets: {verified}", file=sys.stderr)
        return 1
    print(f"Verified both active rulesets on {REPO}: {verified}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
