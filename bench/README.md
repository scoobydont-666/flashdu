# Measuring Flashdu

Use [workloads.py](workloads.py) to compare more than a cached root total. The
original [bench.py](bench.py) still runs the startup, root, write, truncate and
1,000-file burst measurements used by the historical results. The two programs
create their own temporary directories and stop their own watchers. Use a
dedicated local filesystem with sufficient free inodes and space.

## Running the workload suite

From the repository root on Linux with Python 3.10+, GNU coreutils and a
compiled Flashdu, run the following.

```sh
make
python3 bench/workloads.py --samples 50 --runs 3 --tmpdir . > workloads.json
```

Each trial creates 100,000 mixed files and symlinks in the regular fixture.
A separate fixture creates 100,000 distinct files with two names each. Both
live under the chosen temporary parent, so allow at least 210,000 free inodes,
space for 300,000 directory entries, file allocations, two indexes and their WALs.
The runs are sequential. Repeat on ext4, XFS and OverlayFS using `--tmpdir`
and a different output path for each run. The Linux `stat -f` name can cover
several related filesystems. Record the actual mount type separately.

For a quick functional check, reduce the sample count, sizes and observation
periods. This does not establish performance.

```sh
python3 bench/workloads.py --files 256 --hardlinks 128 --samples 2 \
  --tools none --batch-ms 20 --idle-sec 1 --churn-sec 1 > smoke.json
```

Pass `--binary /absolute/path/to/flashdu` to benchmark an installed package.
The switch `--tools auto` uses locally available optional tools. Use
`--tools dua,gdu` to choose a subset. Nothing is installed by the benchmark.
To require both tools, run the following.

```sh
python3 bench/workloads.py --tools dua,gdu --require-tools --runs 3 --samples 100 > baselines.json
```

`--require-tools` takes an explicit list via `--tools`. It probes a small
fixture before building the full tree. Missing tools, unsupported commands,
a GNU du alias named `gdu`, or unusable byte output from `dua` or `gdu`
fail the run. The preferred commands are `dua --format bytes aggregate
--no-total PATH /dev/null` and `gdu -n -c -p -s --no-prefix PATH`.
A single directory argument causes dua to list its children. The second
operand keeps the requested root intact. Its lookup is included in the
timing and only a zero-byte `/dev/null` row is discarded. The parser accepts
one integer with an optional `b` or `B`, followed by the exact path or its
basename. Tools can legitimately count directory allocation differently.
A numeric mismatch still yields timing data marked `different accounting`
and excludes the ratio. Scan-only adapters such as ncdu need only support
the selected command.

## Queries

Each trial times fresh processes, including startup and stdout capture.
Results are validated after the timer stops. The order rotates by one place
each round following an untimed warmup. An incorrect Flashdu or GNU du answer
aborts the run. Full-tree allocations and apparent sizes are also checked
before and after mutations. On GNU du builds where apparent totals include
directory bodies, the comparison subtracts their `st_size` values.

| Query | What is being measured |
| --- | --- |
| `root` | Cached whole-tree allocation, including sparse files and dangling symlinks |
| `depth8` | Eight short components leading to a subtree containing roughly a quarter of the entries |
| `long_component` | A 72-byte name that forces the SQLite fallback |
| `one_level` | Immediate directory totals and the root with `-d 1` |
| `top20` | Twenty largest children by allocation, checked against sorted GNU du output |
| `json` | A JSON root summary checked for path, allocation, apparent bytes and inode count |
| `all_entries` | A complete `-a` listing of the depth-eight subtree |
| `hardlink_root` | Shared inodes in sibling directories counted once at their common root |

The `top20` GNU du comparator emits all immediate children and the root.
Sorting and filtering are outside its timer. GNU du emits a single numeric
summary for the JSON comparison. Neither pair is used to calculate a speedup.

The standard GNU du invocation stays on one filesystem and reports allocation
in bytes. For whole-directory summaries the optional
[dua](https://github.com/Byron/dua-cli),
[gdu](https://github.com/dundee/gdu) and
[dust](https://github.com/bootandy/dust) adapters try noninteractive output.
[ncdu](https://dev.yorhel.nl/ncdu) runs an unattended scan exporting to the
null device. The JSON records versions and selected flags. Only a parseable
single byte count equal to GNU du on every sample qualifies for a speedup.
An unavailable command, different accounting or a scan without a comparable
number is marked explicitly. Scan-only timings cannot support a speedup claim.

### Cache conditions

Warm trials run by default. Cold-cache testing requires an isolated benchmark
host and an operator-provided reset method. The runner never changes global
cache settings or elevates privileges. An optional
`--cold-hook /absolute/path/to/trusted-program` adds an `external_cold`
series. It invokes the supplied executable directly before **each** measured
process with two arguments, the queried path and the database path, outside
the timer. A nonzero exit aborts the benchmark. The hook must leave the
fixture, database, mount identities and running watcher intact. Label the run
with the reset method and independently verify the intended cache state.
The benchmark cannot authenticate coldness. Index build time is separate
and the daemon remains running in both series.

### Statistics

Each series includes raw elapsed milliseconds, the median, and nearest-rank
p95 and p99. The 95% percentile bootstrap intervals use 1,000 draws and a
fixed seed. Speedup divides the other tool's median by Flashdu's median,
resampling paired rounds for its interval. These intervals describe a single
run and assume independent rounds. Thermal drift, scheduler noise and page
cache effects can violate that assumption. With 50 samples p99 is the maximum.
Use larger samples for tail claims. `--runs` rebuilds both fixtures and
reports the standard deviation of the per-run Flashdu medians separately.
The default is one trial.

## Background cost and convergence

The regular watcher is observed idle for 65 seconds and then receives
100 writes per second for 10 seconds by default. The write workload cycles
over 128 names and overwrites each file with varying content lengths.
`--idle-sec`, `--churn-sec`, `--writes-sec` and `--batch-ms` adjust those
conditions. Both fixtures use the default 100 ms event window unless changed.
Timed reconciliation is off to isolate ongoing work. A normal deployment also
pays for scheduled reconciliation.

- CPU is the watcher's process tick delta as a percentage of one logical
  core. RSS and peak RSS are process memory, separate from the page cache.
- Linux `/proc/PID/io` tracks process-level syscall counts and bytes charged to
  storage. These rates do not equal physical device IOPS. Check the
  `modified_files` list as well as the idle byte counts. SQLite shared-memory
  lock traffic is excluded from the file timestamp comparison.
- Churn reports achieved write rate and time to observe the final logical
  byte count in the committed database. The overhead window covers the
  writer workload and excludes the subsequent drain.
- The hard-link fixture moves one unrelated directory back and forth across
  parents. `moves.change_dir` uses differences in the watcher's cumulative
  nanosecond counter and requires one cross-parent move per sample. Older
  binaries without that counter report null. `moves.rename_to_committed`
  includes the rename, event batch, commit and polling delay. A read-only
  SQLite connection polls at 0.5 ms sleep intervals for convergence. This
  measures an upper bound that includes scheduler delays. It avoids launching
  a new CLI for every poll.

Compare the internal p95 to the 10 ms move budget and the churn CPU figure
to the 2% single-core target using the actual workload and host. Performance
thresholds are intentionally separate from correctness CI.

## Hosted comparisons

[Benchmark comparisons](../.github/workflows/benchmarks.yml) runs on changes to
the harness and by manual dispatch. It verifies pinned amd64 releases of dua
and gdu in a temporary folder, then records 50 warm samples per scenario on a
GitHub-hosted VM. The run retains the raw JSON for 30 days. Machine load varies
across hosts. CI checks the answers independently of any speed target.
