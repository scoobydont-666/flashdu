# Getting help

Start with the [operations guide](docs/operations.md#accuracy-and-operating-limits) and `flashdu status --json`. A healthy live watcher reports `ready`. For a systemd user service, inspect `journalctl --user -u flashdu.service` locally.

If the totals differ, compare `du -sx -B1` and `flashdu -sB1` on the same stable tree. Put the index outside that tree. Check the watch budget, mount boundaries, hard links and excluded state files. Allow an event batch to commit.

Use [Issues](https://github.com/scoobydont-666/flashdu/issues) for a reproducible bug or proposal. Replace private paths and hostnames with synthetic examples. Follow [SECURITY.md](SECURITY.md) for sensitive reports.
