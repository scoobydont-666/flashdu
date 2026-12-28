# Changelog

## 1.1.1 · candidate

- Respect Linux mount IDs, track device and inode pairs throughout the graph and recheck speculative allocations after close.
- Add an optional single filesystem mark with automatic inotify fallback and expose its coverage in `kernel` and `status`.
- Limit directory move work to affected hard links. Recover from queue overflow with backoff and reclaim pinned WAL space after readers leave.
- Publish monotonic heartbeats without idle disk writes. Use `watch --sample-idle` to keep recording volume observations between changes.
- Support symlinked query prefixes, binary and decimal block units, status exit codes, service readiness and watchdog notifications.
- Exercise multiple filesystems, both native executables under sanitizers, crash recovery and package lifecycle in CI. Generate release manifests directly from a version tag.
- Add eight benchmark scenarios with confidence intervals and watcher resource accounting.

**Upgrade.** Stop legacy writers, install both executables together and restart the selected watcher. The new writer migrates schemas 1 and 2 to 3, including existing directory history. An older writer needs a separate database.

## 1.1.0 · initial candidate

- Track directory history, rank growth and forecast volume exhaustion from free-space observations.
- Group same-size files by verified SHA-256 and estimate reclaimable regular-file blocks across selections.
- Search indexed names with built-in concepts or an optional local embedding file.
- Export path-free reports, validate fleet totals, and turn a committed report into a HIVE graph delta.
- Export Prometheus metrics and supply a textfile timer, recording rules, alerts and a Grafana dashboard.
- Probe kernel capabilities, optionally supplement inotify with fanotify hints and provide an experimental eBPF tracing exercise.
- Add `--require-live`, package and CI checks, a contributor guide and an owner-run repository policy verifier.

**Upgrade.** Stop the old writer. Keep both new executables together. The next scan or watch upgrades a version 1 index to version 2 and rebuilds the search index. History begins with observations collected by 1.1. Keep the state directory private. Use a separate DB for rollback to 1.0. The new build needs SQLite with FTS5 and JSON, plus OpenSSL 3.

## 1.0.0 · initial public version

Introduced the native Linux watcher, cached summaries, hard-link-aware totals, SQLite fallback, systemd services and reproducible GNU du comparisons.
