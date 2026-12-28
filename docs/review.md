# What we checked before proposing 1.1.1

The goal is an accurate directory total within seconds of ordinary changes. A fast stale answer or an overstated cleanup estimate can prompt the wrong action. These are the cases that shaped the implementation.

| Failure mode | Change and evidence |
| --- | --- |
| A long initial scan misses a rename or a burst fills the event queue | Watches go in before enumeration. Name indexing drains queued events in batches. [Startup](../tests/startup.py), [churn](../tests/churn.py) and [overflow](../tests/overflow.py) exercise rechecks and repair. |
| OverlayFS files use different device numbers or collide on inode numbers | Mount IDs define coverage. The graph uses both device and inode. [Identity tests](../tests/identity.py) exercise collisions, partial coverage and the legacy fallback. The [CI fixture](../.github/ci/filesystems.sh) verifies a split-device overlay. |
| A file returns preallocated blocks after the final write event | Two scheduled metadata checks re-resolve the inode, including after a rename. The [reclamation test](../tests/identity.py) changes the observed block count without sending a new event. |
| Idle monitoring rewrites the database or a clock step misreports liveness | Kernel locks carry monotonic heartbeats. [Regression tests](../tests/multifs_and_regressions.py) check writer identity, descriptor lifetime, reattachment and a quiet WAL. |
| A crashed writer leaves a plausible cache | The fast client checks liveness and can fall back to SQLite. [Live cache tests](../tests/live.py) cover moves, cache contention and partial state. Use `--require-live` when an offline answer is unacceptable. |
| A name moves while a vector vocabulary is loading | Load vectors outside the read transaction and acquire a fresh snapshot. A [synchronized test](../tests/intelligence.py) renames an entry between the two reads. |
| A name index silently drifts after restart or migration | Each current writer rebuilds the name index during reconciliation. Schema 3 migrates the inode index and directory history from versions 1 and 2. [Timeline tests](../tests/timeline.py) cover upgrade, restart and retention. |
| A rising directory size yields a false time-to-full forecast | Sample actual available filesystem blocks and require a usable trend. [Forecast tests](../tests/timeline.py) separate per-directory rates from the volume and check gaps, resets and sparse samples. |
| A link outside the index makes a cleanup estimate too large | Compare the selected identities with live link counts. Verify names and identities before and after reading duplicate candidates. See the [storage review](review-storage.md). |
| Repeated node reports double the fleet total or produce an order-dependent answer | Exclude ambiguous IDs, report partial results and return 2. [Fleet tests](../tests/intelligence.py) check both input orders, stale heartbeats, data types, SSH arguments and Git blob identity. |
| A broken collector leaves a misleading dashboard | Publish metrics atomically and alert on stale exports independently of watcher readiness. [Collector tests](../tests/observable.py) exercise failure paths, label escaping and dashboard contracts. |
| Mount notifications are unavailable | Keep inotify active and report capability errors. [Kernel tests](../tests/kernel.py) check the actual host path and separately feed synthetic records through the parser. |
| A merge restriction accidentally exempts the owner from review | Separate the update rule from the no-bypass review and CI rules. [Policy tests](../tests/governance.py) use simulated GitHub responses. Check actual enforcement using the [maintainer guide](../admin/README.md). |

## Remaining validation

- Reproduce the [workload suite](../bench/README.md) on the target volume with representative directory depth, contention and churn. Look at p95 visibility and full-walk time alongside median summaries.
- CI exercises both types of fanotify mark on a dedicated test volume. Check permissions on the intended mount before enabling either mode. The optional bpftrace experiment still needs a tracing host.
- Validate remote SSH collection with configured host keys and clocks. The local tests use a substitute SSH command. The HIVE exporter produced a schema-valid record from a synthetic Git commit. Actual ingestion is an operator step.
- Import the dashboard into a staging Grafana instance, check the recording rules against the deployed backend and test stale-export alerts. Local checks cover the files and exporter, without a running monitoring cluster.
- Check GitHub's active rules before treating the branch as protected. The policy files alone cannot enforce merge restrictions.
