# Flashdu 1.0.0 verification

## Measured performance

The runs used the executables extracted from the accompanying amd64 package.
The workload is an allocated-space summary of one whole indexed tree.
All durations below are milliseconds. Each query starts a new process, reads
one line of output and exits. Both commands had warm filesystem metadata.
The initial walk is shown separately. The speedup divides the median GNU du
time by the median Flashdu time, using unrounded samples.

| Files | Query pairs | Build to ready | GNU du p50 | Flashdu p50 | Flashdu p95 | Speedup |
|---:|---:|---:|---:|---:|---:|---:|
| 100,000 | 40 | 1687.222 | 189.165 | 1.064 | 4.978 | 177.74× |
| 1,000,000 | 10 | 9479.178 | 2248.098 | 3.478 | 10.718 | 646.36× |

These update latencies include the time to perform the change, the 100 ms
batch window, indexing, and observing the result via a fresh CLI subprocess.
Polling sleeps 10 ms between probes. Burst measurements start before the first
operation and end once the whole new root total is visible. With ten changes
the nearest-rank p95 equals the largest observation.

| Files | Changes per series | Append p95 | Allocated size p95 | Create 1,000 | Delete 1,000 | Final RSS | DB with sidecars |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 100,000 | 25 | 117.504 | 114.976 | 232.776 | 115.115 | 12.5 MiB | 16.8 MiB |
| 1,000,000 | 10 | 116.384 | 112.464 | 121.127 | 109.971 | 42.5 MiB | 101.6 MiB |

Each run began with a newly created tree on the Linux workspace ext4 mount.
GNU stat reports this filesystem family as ext2/ext3 in the JSON. The kernel
mount entry reported ext4. The host reported x86-64, an AMD EPYC 9V74 CPU,
Linux 6.18.64 and Debian 13.7. Compiler was GCC 14.2. GNU du was coreutils
9.7. No cache drops or CPU pinning were used. One of every 16 files initially
contained 4 KiB, and all others were empty. Every leaf held 100 files. The
workload exercises metadata, including 1,000-file create and delete bursts.
Both runs checked agreement with GNU du on allocated and apparent bytes.

Use these results for this workload only. The comparison excludes the initial
index cost from warm lookups. Small directories, listing all files, a different
storage device and write-heavy trees can give very different results.
The initial storage sample can race a WAL checkpoint or publication of the
optional directory table. The final storage measurement includes all sidecars.

## Reproduce

Run these from the source directory after make. The fixture needs enough free
inodes for all files plus directories. Point --binary to installed flashdu to
repeat with the packaged client.

```sh
python3 bench/bench.py --files 100000 --queries 40 --changes 25 --json
python3 bench/bench.py --files 1000000 --queries 10 --changes 10 --json
```

## Checks

- The package was extracted and both executables compared byte for byte with
  the build. 22 tests passed against the extracted package on ext4.
- The same tests passed on tmpfs with a separately built engine under
  AddressSanitizer and UndefinedBehaviorSanitizer. LeakSanitizer could not
  run under the workspace's process tracing restrictions, so leak detection
  was disabled. The static client was exercised as the release build.
- The startup regression moved a file into an unvisited parent while scanning.
  The pre-fix result was zero instead of 24 apparent bytes. The release
  recognized the move and returned 24 bytes on both filesystems.
- The overflow test stopped only its own watcher and generated 16,392 move
  notifications against a 16,384-event kernel queue. The previous generation
  stayed readable. The watcher recorded overflow, repaired the tree, and
  tracked subsequent writes.
- systemd-analyze verified both unit files with the executable path redirected
  to the extracted package. No systemd manager or Ubuntu machine was available
  for an actual install and boot test. The examples in extras/queries.sql were
  checked through SQLite's read-only API on a temporary index.
- See release.log, release-sanitizer.log, 100k.json, 1m.json and the SHA-256
  manifests in this directory for the test and artifact identities.
