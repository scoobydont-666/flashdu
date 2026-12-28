# Storage report review

## What the reports guarantee

`src/storage.cpp` uses the read-only database connection for one indexed
selection. Overlapping arguments share a temporary table keyed by directory
entry ID. The command releases the main database transaction before it opens
file contents. Sorting, grouping and fingerprints use temporary SQLite
tables that can spill to disk. The digest loop reuses one 256 KiB buffer.
Each result group streams to stdout.

The indexed root must still match its recorded device and inode. A lookup
of a descendant uses a pinned root descriptor with `RESOLVE_BENEATH` and
`RESOLVE_NO_SYMLINKS`. A candidate first receives an `O_PATH` handle.
The code checks that the target is a regular file with the expected device,
inode and logical size before reopening that descriptor for reading through
`/proc/self/fd`. It bounds the read by the verified size. An early EOF,
shortened file, changed identity, observed changes to size, allocation,
link count, modification time or change time, and an unavailable path can
all invalidate a candidate. It rechecks matching names while reporting.

For reclaim estimates, all selected names of an identity must verify.
The number of selected names must equal the current hard-link count to
qualify as reclaimable. Repeated arguments cannot raise this count. A link
created outside the index since the scan still prevents a claim of savings.

## Tests

Run the storage suite against a build of the current checkout.

```sh
make
python3 tests/storage.py
```

To exercise an installed build use `FLASHDU=/absolute/path/to/flashdu python3 tests/storage.py`.
The suite uses temporary directories, SQLite, the actual CLI, real hard links,
a FIFO, sparse files and independent Python SHA-256 calculations. Eight
integration cases passed on the Linux development build.

| Condition | Expected outcome |
| --- | --- |
| Overlapping file and directory selections | One candidate per device and inode, no extra copies from hard links |
| Link created outside the indexed tree | Retained bytes increase even without a rescan |
| A directory or leaf replaced with a symlink to the same inode | The replacement cannot be used to read contents or claim savings |
| Missing indexed alias | Reclaim omits the identity, duplicate detection can use another valid alias |
| Same length with different bytes | A fresh digest separates distinct contents |
| Multiple matches per size, singleton sizes and large thresholds | Separate groups, no hashing of unique sizes, 64-bit thresholds |
| Empty files, FIFO, invalid UTF-8 and embedded controls | No FIFO reads, valid JSON and exact filename recovery |
| Stale root, changed length and out-of-scope inputs | Error or explicit partial report, never a silently inflated total |

Two additional manual checks ran on the Linux development build.

1. Two sparse 64 MiB files were hashed under a 48 MiB address-space limit.
   The digest matched Python SHA-256. The report distinguished 64 MiB of
   redundant logical data from zero allocated file blocks on the test volume.
2. A live watcher indexed two sparse 64 MiB files. On the first candidate
   open event, the test paused the hash process and truncated that file.
   The watcher advanced from generation 1 to 2 while the reader was paused.
   A passive SQLite checkpoint processed all six WAL frames. On resume the
   reader omitted the changed identity, reported no match, marked the
   result incomplete and returned exit code 2.

## Limits to retain in the user interface

The file checks observe live metadata at several instants. They cannot
provide a simultaneous filesystem snapshot. New files, inode reuse,
concurrent renames and changes after a check remain possible. A successful
report covers the indexed selection. It cannot certify a changing tree or
authorize automated deletion. A hash match does not evaluate ownership,
permissions, extended attributes or whether either copy is still needed.

The allocation estimate is limited to ordinary hard links. Shared extents,
snapshots and space held by open files can reduce or delay actual savings.
Read access can update access times if the filesystem declines `O_NOATIME`.
Reports can expose sensitive filenames and fingerprints. Keep them private.
