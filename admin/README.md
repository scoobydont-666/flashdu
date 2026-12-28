# Protect Flashdu main

Only the owner can run the connected commands. The helper checks the authenticated GitHub.com login and user ID (`scoobydont-666`, `262070388`), the public repository (`scoobydont-666/flashdu`, `1514936639`), admin access and the default branch. Use Python 3 and GitHub CLI already authenticated with repository administration access. Keep credentials out of the script and checkout.

**Check review and CI availability first.** An owner who authors a PR cannot approve it. The latest reviewable push also needs approval from someone other than its pusher. Without another eligible reviewer, an owner-authored change can be blocked indefinitely. The helper grants nobody access. The sole CODEOWNER receives review requests, but mandatory CODEOWNER approval would prevent that owner from landing their own work. The first PR may lack a runnable workflow or await Actions authorization. A missing required check will block merging.

Run from the repository root. With no arguments the helper prints both JSON policies entirely offline.

```sh
python3 admin/protect-main.py
python3 admin/protect-main.py --verify
```

To create missing rulesets and verify their effective rules on `refs/heads/main`, run the following command.

```sh
python3 admin/protect-main.py --apply
```

1. **Flashdu main review and CI** requires a PR, one approval, fresh approval after new reviewable pushes, resolved conversations, and the up-to-date `Build and test` check from GitHub Actions app `15368`. It blocks deletion and force pushes. Nobody bypasses this ruleset.
2. **Flashdu main owner merges** restricts updates. Its only exception is the specific owner user through a pull request. The first ruleset still applies to that user.

The helper only creates missing rulesets. It stops on conflicting protections, missing effective rules, changed settings or incomplete readback. It neither edits nor deletes existing rulesets. The two writes are separate. If GitHub rejects the individual `User` actor, the first ruleset remains in place and **owner-only merging is unverified**. No broader exception is substituted. Inspect [repository rules](https://github.com/scoobydont-666/flashdu/settings/rules) and run `--verify` before retrying. A nonzero exit means the complete policy has not been verified. The helper verifies configuration and active branch rules without attempting a live merge.

Run the offline regression tests with `python3 tests/governance.py`. GitHub documents the [ruleset REST fields](https://docs.github.com/en/rest/repos/rules#create-a-repository-ruleset) and [how rulesets combine](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-rulesets/about-rulesets#about-rule-layering).
