# Flashdu 1.1.1 working baseline

One warm run on Linux x86-64, ext4, GNU coreutils 9.7. The [measured revision](https://github.com/scoobydont-666/flashdu/commit/d8540fb5cb1fd136fc3c5ef03e53e27367b25898) predates the optional filesystem mark and SQL statement reuse. The [raw JSON](workloads.json) includes every timing, bootstrap intervals, resource counters, starting and ending totals. Each command starts a fresh process. The two indexes were built separately and the writer used inotify, 100 ms batches and no periodic walk.

| Query | Flashdu median | Flashdu p95 | GNU du median | Ratio of medians with 95% interval |
| --- | ---: | ---: | ---: | ---: |
| Summary of 100,000 mixed entries | 1.17 ms | 5.11 ms | 256.83 ms | 219× (206–243) |
| Summary at depth eight | 1.78 ms | 10.88 ms | 94.28 ms | 53× (41–67) |
| Summary with a 72-byte component | 10.66 ms | 24.81 ms | 86.17 ms | 8.1× (7.4–9.6) |
| One level of directories | 10.31 ms | 21.13 ms | 275.20 ms | 26.7× (24.1–30.8) |
| Largest 20 | 9.07 ms | 19.71 ms | — | Different output |
| JSON summary | 8.55 ms | 18.59 ms | — | Different output |
| List every entry under the deep directory | 43.62 ms | 88.19 ms | 120.28 ms | 2.8× (2.5–3.1) |
| Summary of 100,000 inodes with two names each | 1.45 ms | 9.56 ms | 601.63 ms | 416× (350–455) |

The mixed tree took 1.52 s to index. The hard-link tree took 4.98 s. Moving a directory containing a single marker across parents with 100,000 unrelated shared inodes took 0.69 ms p95 inside the graph and 115.03 ms p95 from rename to visibility in SQLite. Both trees ended with zero reported errors, skips and overflows.

The watcher issued zero write calls over 65 idle seconds. During 1,000 writes in 10 seconds it used 4.30% of one core, above the 2% goal. Its RSS after churn was 16.3 MiB. No observation here establishes a cold-cache speedup. At 50 samples p99 is the maximum. The ncdu observations measure scans only. The local host lacked dua and gdu. The [hosted comparison](../../.github/workflows/benchmarks.yml) requires both and publishes separate data for the tested commit.

## Reproduction

From a checkout of the measured revision, use an ext4 working directory with enough free space and inodes.

```sh
make
mkdir -p build
python3 bench/workloads.py --files 100000 --hardlinks 100000 --samples 50 \
  --idle-sec 65 --churn-sec 10 --tmpdir build > workloads.json
```

See the [measurement guide](../../bench/README.md) for accounting differences, alternate filesystems, optional tools and experimental controls.
