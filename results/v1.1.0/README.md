# Flashdu 1.1 benchmark notes

These runs used locally compiled, optimized x86-64 executables with the default Makefile flags and GNU coreutils 9.7. The benchmark generates 100 files per leaf. One in 16 contains 4 KiB. The others are empty. The state directory sits outside the indexed tree. The host reported a 4096-byte filesystem block size. The JSON files include the kernel, filesystem type and query method.

```sh
make
python3 bench/bench.py --files 100000 --queries 40 --changes 25 --json
python3 bench/bench.py --files 1000000 --queries 10 --changes 10 --json
```

Allow enough free inodes for the fixture. Use `--tmpdir` to select a local volume. Run the sizes separately. The benchmark waits for readiness, checks allocated and logical totals, alternates execution order between full CLI invocations and compares the answers on every pair. Speedup is the ratio of unrounded medians. It does not include initial indexing or attempt to clear filesystem caches.

| Measured quantity | [100k data](100k.json) | [1M data](1m.json) |
| --- | ---: | ---: |
| Initial files per second | 113,234 | 77,641 |
| Summary pairs | 40 | 10 |
| Flashdu p95 | 3.353 ms | 4.101 ms |
| GNU du p95 | 297.978 ms | 2,433.768 ms |
| Median speedup | 155.37× | 1,490.67× |
| Appended bytes visible, p95 | 199.337 ms | 114.839 ms |
| Allocation visible, p95 | 113.350 ms | 137.670 ms |
| 1,000 creates through visibility | 181.705 ms | 268.525 ms |
| 1,000 deletions through visibility | 152.093 ms | 208.058 ms |
| Final watcher RSS | 16.3 MiB | 45.2 MiB |
| Final index and sidecars | 18.6 MiB | 111.4 MiB |

Each change series has 25 and 10 observations respectively. With 10 samples p95 is the maximum. Each visibility interval starts before the operation, includes the 100 ms batch window and ends when CLI polling observes the target size. Polls sleep 10 ms between probes. Tree generation and teardown are excluded. Actual usage depends on name length, churn, history and WAL checkpoints. An indexer consumes CPU and I/O even when nobody queries it. Short-lived trees may never repay the initial walk.

For historical comparison, the [1.0 run](../v1.0.0/VERIFICATION.md) predates the name and time indexes. It was a separate execution. The difference between these measurements does not isolate the cost of either feature.
