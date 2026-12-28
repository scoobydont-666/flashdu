# Flashdu 1.1.1

du, but in a flash!

[MIT license](../LICENSE)

Flashdu is a C++17 disk usage index for local Linux filesystems. Its foreground
watcher runs under systemd or your preferred supervisor. A summary reads cached
totals in time proportional to path depth. Queries never walk the requested
subtree. The index stores names, graph edges, inode identities and sizes.
Only the opt-in duplicates command reads indexed file bodies.

## Install on Ubuntu 24.04

After building the package, install it from the output directory. It includes the native
client, engine, manual page and two optional service units. Installation starts
neither service and leaves GNU du intact.

```sh
sudo apt install ./flashdu_1.1.1_amd64.deb
systemctl --user daemon-reload
systemctl --user enable --now flashdu.service
flashdu status
```

The user service watches your home directory while your user manager runs.
The first walk takes time. Wait for `ready` before relying on live totals.
For the first few milliseconds the index may not exist yet. To see logs use
`journalctl --user -u flashdu.service`. To stop it use
`systemctl --user disable --now flashdu.service`. Removing the package leaves
the private index in place. The package stops managed services for upgrades and removal. Explicitly start the desired service again after upgrading. Stop any manually launched writers yourself.

## Useful queries

```sh
flashdu -sh "$HOME"                  # total allocated space
flashdu -hd 1 "$HOME"                # directory breakdown, one level
flashdu --top 20 -h "$HOME"          # largest immediate children, including files
flashdu --json --top 20 "$HOME"      # array with allocated, apparent, items, kind
flashdu -sB1 "$HOME"                 # allocated bytes
flashdu -sb "$HOME"                  # apparent bytes
flashdu -a -0 "$HOME"                # raw filenames, NUL delimited
flashdu status --json                # coverage, events, errors and freshness
systemctl --user reload flashdu      # force full reconciliation
```

Without a path Flashdu queries the current directory. Output paths are absolute.
Use `--` before a filename that looks like a command or option.
Most common GNU du options are supported. See `flashdu --help` for the exact set.
Default output uses 1024-byte units rounded up. Human-readable output uses base 1024. For `-B` use bytes or a positive
multiplier and K through E. K and KiB mean 1024, KB means 1000. The multiplier
defaults to one. Overflow and zero units fail with exit code 1.
Text output quotes control characters. Use `-0` for byte-exact filenames.
Invalid UTF-8 in JSON is replaced for display and preserved in `path_hex`.

## Select a different root or mount

To index a project or mounted volume, choose one database per root. Start
this command in its own terminal or use it as a service ExecStart.

```sh
flashdu --db "$HOME/.cache/flashdu/data.db" watch /data --batch-ms 100 --rescan-sec 3600
```

In another terminal run the following.

```sh
export FLASHDU_DB="$HOME/.cache/flashdu/data.db"
flashdu status
flashdu -sh /data
flashdu -hd 1 /data
flashdu --top 20 -h /data
```

For a one-time offline index replace `watch` with `scan`. A lock prevents
multiple writers. A DB remembers its root. Use a new file to switch roots.
The default file is `$XDG_CACHE_HOME/flashdu/index.db`, falling back to
`$HOME/.cache/flashdu/index.db`. The priority is --db, FLASHDU_DB, then the
default. Use a private local state directory. DB, -wal, -shm, -journal and
-live are reserved names and excluded when indexing the enclosing tree.
The index includes their parent directory. To compare a full tree with GNU du
without those exclusions, place the DB outside that tree.

### Optional root filesystem service

The following service reads metadata as root, including private paths. Its
index is private to root. It stays on the root mount. Use a separate
index for a separate /home, /data or other mounted filesystem. Avoid
running two watchers over the same data without a reason.

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now flashdu-root.service
sudo flashdu --db /var/lib/flashdu/root.db status
sudo flashdu --db /var/lib/flashdu/root.db -sh /
sudo flashdu --db /var/lib/flashdu/root.db --top 20 -h /var
sudo systemctl reload flashdu-root.service
```

Stop using `sudo systemctl disable --now flashdu-root.service`. Consult
`sudo journalctl -u flashdu-root.service` for coverage problems.

## Build from source

Use a Linux toolchain with GCC 11 or later, glibc development files including
the static C runtime, GNU make, and SQLite 3.38+ with FTS5 and JSON, and OpenSSL 3. On Ubuntu these are
available through `build-essential libsqlite3-dev libssl-dev git`. The Linux runtime ABI
declarations in src/sqlite_api.hpp are used if sqlite3.h is absent. No
downloads or vendored database engine are required during the build.
The test suite and benchmark use Python 3.10+, GNU coreutils, Git and a C compiler.

```sh
make
make test
make install PREFIX="$HOME/.local"
"$HOME/.local/bin/flashdu" --version
```

Keep both executables in the same directory. The client resolves its engine via
/proc/self/exe. Source installs copy both executables. To run a user service
for a source install with the prefix above, install the adjusted service file.

```sh
mkdir -p "$HOME/.config/systemd/user"
sed 's|/usr/bin/flashdu|%h/.local/bin/flashdu|' packaging/flashdu.service > "$HOME/.config/systemd/user/flashdu.service"
systemctl --user daemon-reload
systemctl --user enable --now flashdu.service
```

Build the Debian package on a matching amd64 or arm64 system with
`packaging/build-deb.sh build/dist`. The supplied binary package can be built
with GCC on Debian 13 and requires glibc 2.38+, libstdc++6, libgcc-s1 and
libsqlite3-0 and libcrypto.so.3. On other systems rebuild locally.

## How the index works

* SQLite WAL holds a parent/name graph, one record per directory entry and
  an index of file inodes. A directory stores precomputed distinct inode count,
  allocated bytes and apparent bytes. A directory-only SQL index avoids
  enumerating every file in a wide directory when listing subdirectories.
* By default the writer installs an inotify watch before enumerating each directory.
  With [`--fanotify-fs`](kernel.md#watch-a-large-directory-tree-with-a-single-mark)
  the writer can instead map each directory handle under one filesystem mark.
  It reads filesystem metadata with directory descriptors and no-follow lookups.
  It drains events during initial traversal and reconciles queued changes.
* The first notification starts a fixed 100 ms window. Multiple writes to the
  same parent and name collapse into one metadata refresh per batch. Continuous
  writes do not postpone the deadline. A normal file change updates that file
  and its ancestors. A same-tree move can relink the directory edge and keep
  its watches. New subtrees must be read. Ambiguous moves can trigger a rebuild.
* Shared inode groups track how many aliases reach each ancestor. A directory
  charges an inode when coverage goes from zero to one. Cross-parent moves
  use a per-directory reverse index to recompute only affected groups. Each subtree
  is an independent answer. Shared files can appear in two sibling totals
  while their common parent counts them once. Adding sibling sizes is unsafe.
* A static C++ client can answer single-directory -s queries directly from
  a compact, private file called DB-live. Its header holds the root aggregate.
  Child slots use open addressing and match parent ID and exact name bytes.
  The writer locks byte zero while publishing live data and byte one during
  updates. A reader verifies ownership, device/inode, lock, PID and heartbeat.
  After a crash the kernel releases the lock. A contended writer retires the
  table without waiting. The SQLite read path is used on cache miss, long
  components (56 bytes or more), collisions beyond the probe budget, missing
  liveness, listings, files, JSON, and other complex queries. The output
  remains available from the last committed transaction during repairs.
* The default hourly reconciliation covers changes without usable events.
  A restart also performs a full walk because inotify has no offline journal.
  Use --rescan-sec 0 to disable only timed walks. SIGHUP requests a repair.
  Watch overflows trigger automatic reconciliation and increment overflows.

## Health checks and recovery

`flashdu status --json` prints the state even when coverage is incomplete.
Inspect the exit status before using the output. For a regular query, use
`--require-live` to reject stale data.

| Exit | Meaning for status |
| --- | --- |
| 0 | Ready |
| 1 | Argument or database error, or failed explicit live requirement |
| 2 | Degraded coverage |
| 3 | Starting, repairing, offline snapshot, stopped or stale |

The writer holds a database lock for its lifetime. It moves a second byte-range
lock every five seconds using monotonic time. This publishes a heartbeat through
the kernel without changing any file. The live table carries its own pulse.
On process exit the kernel drops both. A stalled pulse older than 30 seconds
invalidates the ready state. Wall time remains in reports and history.
A failed live table attachment is retried on SIGHUP or the next full walk.
After a rebuild, a pinned WAL is checked again while idle so a departed reader
does not leave a large file behind indefinitely.

The systemd units wait for the first committed generation and use the event
loop for watchdog messages. Check coverage separately. An initial degraded
index can still respond to queries. Repeated queue loss during a rebuild backs
off from 100 ms to five seconds. A new failure after unrelated successful
batches starts a fresh retry cycle.

Files with more than 64 KiB of allocation beyond logical EOF are checked again
after roughly 250 ms and 1.5 s. The queue is keyed by device and inode. A
persistent reservation costs at most two follow-up checks per observation.
Later silent filesystem changes can still require a reconciliation walk.

## Accuracy and operating limits

Allocated space is st_blocks times 512, including directory allocations.
Apparent size follows the GNU coreutils 9.7 convention measured here and uses
regular file and symlink lengths, excluding directory lengths. Older GNU du
versions may add directory lengths. Hard links are deduplicated by device and
inode within each result. Reflinked or compressed data, snapshots and open
unlinked files can make totals differ from free-space changes. Symlinks are
leaves. Usage queries resolve symlinks in ancestor components and preserve
the final link itself. A symlink outside the tree can also name the indexed root.
Use real paths for storage analysis. Linux mount IDs exclude other mounts
including bind mounts. Different device IDs for files on one OverlayFS mount
are supported. On kernels without mount IDs, directory device numbers provide
a fallback that cannot distinguish same-device bind mounts. Repeated directory
identities are skipped.
Use local filesystems supporting inotify, POSIX locks and SQLite WAL.

* `ready` means the last completed walk and subsequent batches have no recorded
  coverage errors. It permits the current event window. `age_ms` measures time
  since a committed update. `heartbeat_age_s` measures writer liveness.
* `degraded` means a watch, permission or metadata operation failed. Inspect
  reason, errors, skipped, watches and the journal. Check
  /proc/sys/fs/inotify/max_user_watches against directory count and other
  consumers under this UID. Inotify needs one watch per accessible directory.
  Restore coverage and reload the service. Scan returns 2 on partial coverage.
* `repairing`, `scanning`, `snapshot`, `stopped` and `stale` are distinct
  from live coverage. An existing generation is readable with a warning on
  stderr. An unindexed path or absent generation returns a nonzero status.
  Automation requiring live results can use `--require-live`.
* Event visibility is best effort. Delays include batching, queueing, metadata
  I/O and committing. Very large imports, deep paths, event storms, pressure on
  the kernel watch budget, and full walks can take longer than seconds.
  Writes through unobserved aliases, some memory-mapped writes, filesystem
  mount changes and changes made by remote clients may need a repair walk.
  Use a shorter reconciliation interval where appropriate. The index is a
  disposable metadata cache and cannot recover deleted file contents.
* The one-writer design keeps readers on committed snapshots. WAL can grow
  while long readers hold a snapshot. Budget disk space for both the database
  and its journal during rebuilds. A live cache rejected after moving the DB
  or losing power only costs performance. With all writers stopped, move the
  entire dedicated state directory aside and reindex to recover a fresh set.

## Reproduce the measurements

```sh
make test
python3 bench/bench.py --files 100000 --queries 40 --changes 25 --json
```

Use --tmpdir to choose a local filesystem with sufficient free space and
inodes. The fixture has 100 files per leaf, with a 4096-byte payload in one
file out of 16. The benchmark creates a fresh DB, checks both size metrics,
then alternates whole CLI invocations of GNU du -sx -B1 and flashdu -s -B1.
Both use warm filesystem metadata. It reports the ratio of medians, separate
initial build time, observed change latency via CLI polling, bursts of 1000
creates and deletions, daemon RSS, and storage including sidecars.
The source archive includes machine-readable results in results/. A speedup
on a large tree does not predict listing speed or the speedup on small trees.
