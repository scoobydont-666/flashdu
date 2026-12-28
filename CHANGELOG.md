# Changelog

## 1.1.0 · candidate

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
