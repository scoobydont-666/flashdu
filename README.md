<p align="center">
  <img src="docs/assets/flashdu.svg" alt="Flashdu — du, but in a flash!" width="100%">
</p>

<p align="center">
  <a href="https://github.com/scoobydont-666/flashdu/actions/workflows/ci.yml"><img alt="Build and test" src="https://github.com/scoobydont-666/flashdu/actions/workflows/ci.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="MIT license" src="https://img.shields.io/badge/license-MIT-dcff52?style=flat-square&amp;labelColor=101e35"></a>
  <a href="docs/operations.md"><img alt="Linux, C++17" src="https://img.shields.io/badge/Linux-C%2B%2B17-54f5d4?style=flat-square&amp;labelColor=101e35"></a>
  <a href="results/v1.1.0/1m.json"><img alt="1 million files benchmark, 1.43 ms median warm summary" src="https://img.shields.io/badge/1M%20files-1.43%20ms%20warm%20p50-dcff52?style=flat-square&amp;labelColor=101e35"></a>
</p>

<p align="center">
  <strong>Disk usage at the speed of a lookup.</strong><br>
  <a href="#try-it">Try it</a> ·
  <a href="#measurements">Benchmarks</a> ·
  <a href="#go-deeper">Commands</a> ·
  <a href="docs/operations.md">Operations</a> ·
  <a href="CONTRIBUTING.md">Contribute</a>
</p>

Flashdu keeps directory sizes up to date in the background on Linux. Run
`flashdu -sh` for a total, ask what grew overnight, or check whether a cleanup
would actually free space. Your files stay local. The watcher reads metadata
and writes a private index. You can keep GNU `du` installed alongside it.

## Try it

From the root of this checkout on Ubuntu 24.04 or Debian 13, build the two
native executables. The example indexes your home directory.

```sh
sudo apt install build-essential libsqlite3-dev libssl-dev git python3
make
./flashdu watch "$HOME"
```

Leave the watcher running. From another terminal in the checkout, wait for
`ready` and try the following commands.

```sh
./flashdu status
./flashdu -sh "$HOME"                      # total allocated space
./flashdu -hd 1 "$HOME"                    # one directory level
./flashdu --top 10 -h "$HOME"              # biggest files and directories
./flashdu growth "$HOME" --since 24h       # which directories grew?
./flashdu --require-live -sB1 "$HOME"      # allocated bytes, live index only
```

Press Ctrl+C to stop the watcher. To keep it running at login, use the
[systemd guide](docs/operations.md). For a native amd64 or arm64 Debian package run
`packaging/build-deb.sh build/dist`. To test a different root, supply a
separate `--db` to the watcher and queries. A one-time `scan` creates an
offline snapshot.

## Measurements

The [workload suite](bench/README.md) times eight query patterns including
depth-eight lookups, long names, full listings and a hard-link-heavy tree.
It measures idle writes and CPU during churn, checks every answer and reports
p50, p95, p99 and bootstrap confidence intervals. Run it on your target volume.

```sh
python3 bench/workloads.py --samples 50 --runs 3 --tmpdir . > workloads.json
```

### 1.1.1 development measurements

In [50 warm rounds on ext4](results/v1.1.1/README.md), Flashdu summarized
100,000 mixed entries in **1.17 ms** at the median. GNU du took 256.83 ms.
That 219× speedup applies to the root summary. The depth-eight subtree
measured 53×, a long name requiring SQLite measured 8.1×, and a full
listing measured 2.8×. Initial indexing took 1.52 seconds.

The watcher made no writes during 65 idle seconds. At 100 writes per second
it used 4.3% of one CPU core in that trial. The [raw measurements](results/v1.1.1/workloads.json)
include tails, uncertainty and the hard-link workload.

### Historical 1.1.0 baseline

**1.433 ms for a million-file tree** on the original Linux host with 1.1.0. Each timing
includes launching the CLI and reading the result. The first walk is a separate
cost. These are warm allocated-space summaries of the whole tree.

| Files | First index | GNU du median | Flashdu median | Median speedup | Change visible at p95¹ |
| ---: | ---: | ---: | ---: | ---: | ---: |
| [100,000](results/v1.1.0/100k.json) | 0.88 s | 201.295 ms | 1.296 ms | **155×** | 113 ms |
| [1,000,000](results/v1.1.0/1m.json) | 12.88 s | 2,136.794 ms | 1.433 ms | **1,491×** | 138 ms |

¹ Allocated-space changes measured by writing or truncating a file and
polling a fresh CLI process. Both trees matched GNU du for allocated and
apparent bytes. The million-file watcher used about **45 MiB RSS** and
**111 MiB of on-disk state** after the run. The two runs used 40 and 10
query pairs respectively. Hardware, cache state, tree shape and competing
I/O matter. Full listings, duplicate scans and small trees have different
costs. [Method and raw results](results/v1.1.0/README.md)

```sh
make test
python3 bench/bench.py --files 100000 --queries 40 --changes 25 --json
```

## Go deeper

| Question | Command or integration | Guide |
| --- | --- | --- |
| When did that directory grow? | `flashdu history ~/Downloads --since 7d` | [History and growth](docs/timeline.md) |
| When might this volume fill up? | `flashdu forecast --since 7d --json` | [Forecast assumptions](docs/timeline.md#interpret-a-forecast) |
| Which large files have identical content? | `flashdu duplicates --min-bytes 104857600` | [SHA-256 matching](docs/storage.md) |
| How many blocks would those names release? | `flashdu reclaim ~/Downloads ~/Videos` | [Surviving hard links](docs/storage.md#check-hard-links-before-cleanup) |
| What are my machines using? | `flashdu fleet --host node-a --host node-b` | [SSH, JSON and HIVE](docs/fleet.md) |
| Where are my model weights? | `flashdu search "largest model weights" --top 10` | [Names and local vectors](docs/search.md) |
| Is the index keeping up? | `flashdu metrics` | [Grafana, Prometheus and VictoriaMetrics](integrations/observability/README.md) |
| Which kernel features can I use? | `flashdu kernel --json` | [fanotify and experimental eBPF](docs/kernel.md) |

Only `duplicates` opens indexed files to compare their contents. Reclaim is
an estimate. Flashdu never deletes the selected files. Search uses names and
optional local word vectors. A forecast needs enough observations to estimate
a trend. Fleet collection is opt-in.

## Under the hood

1. **Walk once.** By default a C++17 writer sets an inotify watch before reading each
   directory. A SQLite graph links parents, names and file identities. It
   stores distinct inode counts and allocated and apparent sizes by directory.
2. **Update changed paths.** Events for a name coalesce within a 100 ms
   window. The writer adjusts affected ancestors and keeps the search index
   and history in the same committed generation.
3. **Look up a total.** A small native client reads a live directory table.
   A lookup costs roughly one step per path component. Complex queries and
   cache misses use a consistent SQLite snapshot.
4. **Recover.** Queue overflow, restart or SIGHUP triggers reconciliation.
   A periodic walk also covers changes Linux may not report. The status
   command distinguishes live, degraded, repairing and cached states.

### What to expect

Flashdu stays on one mount per index and treats symlinks as leaves.
Each subtree counts a hard-linked file once. Two sibling totals can share
a file, so adding them can overstate their parent's size. Snapshots,
reflinks and open deleted files can affect free space independently.

For trees that exceed the host's inotify budget, see the
[optional single filesystem mark](docs/kernel.md#watch-a-large-directory-tree-with-a-single-mark)
and its permissions and fallback behavior.

A normal change usually appears within one batch plus I/O time. A heavy
import, watch exhaustion or a full rebuild can take longer. Inspect
`flashdu status --json` before automating decisions. Use `--sample-idle` to persist capacity observations during quiet periods. See [accuracy and
operating limits](docs/operations.md#accuracy-and-operating-limits) and
[the review findings](docs/review.md).

---

[MIT license](LICENSE) · [Changelog](CHANGELOG.md) ·
[Support](SUPPORT.md) · [Security](SECURITY.md) ·
[Code of conduct](CODE_OF_CONDUCT.md) · [Contributing](CONTRIBUTING.md)
