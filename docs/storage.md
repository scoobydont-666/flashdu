# Duplicate files and reclaim estimates

Use `duplicates` to identify separate files with matching content. Use
`reclaim` to estimate how much allocated space a set of files could release.
Both commands produce reports. Neither command removes files, changes hard
links, or records fingerprints in the index.

## Find large duplicate files

```sh
flashdu duplicates --min-bytes 104857600 "$HOME/Downloads" "$HOME/Videos"
flashdu duplicates --json --require-live "$HOME/Downloads"
```

With no path arguments the selection is the entire indexed root. Explicit
paths can name directories or files. Flashdu combines overlapping selections,
skips symlinks and ignores special files. Use the canonical indexed root when
supplying absolute paths. Relative arguments are resolved from the working
directory.

The first command checks files at least 100 MiB long. The threshold applies to
logical length and defaults to one byte. Use `--min-bytes 0` to include empty
regular files. Flashdu first groups indexed entries by length and discards any
size with only one file identity. For each remaining identity it hashes one
readable representative using OpenSSL EVP SHA-256. Two names for one inode
are a single file. Reading file contents is specific to this explicit command.

Each JSON group contains `size` in bytes, `sha256`, `copies`, and `files`.
Each member reports an absolute `path`, a `file_id` string in device:inode
format, the live number of hard links in `links`, and `allocated` bytes.
A filename with invalid UTF-8 also has a byte-exact `path_hex`. Groups are
ordered by decreasing logical length, then by digest. The
`redundant_apparent_bytes` total counts all but one copy per group at logical
length. Sparse files, hard links, and shared extents can make physical savings
much smaller. Matching size and SHA-256 identify candidates for review.
Confirm contents, metadata and backup requirements before removing any file.

## Check hard links before cleanup

```sh
flashdu reclaim "$HOME/Downloads"
flashdu reclaim --json -a "$HOME/Downloads" "$HOME/Archives"
```

This command uses live metadata without reading file contents. It combines
all arguments into one proposed removal set. If a file has two names and
both names are selected, its allocation contributes once to the estimate.
If even one link would survive, its allocation contributes to shared space.
The live link count includes links outside the indexed root.

| JSON field | Meaning |
| --- | --- |
| `files`, `names` | Distinct verified regular files and the number of selected directory entries for them |
| `allocated_bytes` | Sum of `st_blocks × 512` once per verified device and inode |
| `shared_bytes`, `shared_files` | Allocation and file count with at least one surviving hard link |
| `outside_links` | Number of links outside the selection, including any beyond the indexed root |
| `reclaimable_bytes` | Allocated bytes minus shared bytes under this hard-link model |
| `details` | With `-a`, one representative path per file, its ID, allocation, selected link count and total links |

The estimate covers regular files. It excludes directory bodies and symlinks.
Snapshots, reflinks, deduplication, filesystem compression and open descriptors
can change how much space becomes free or when that happens. Flashdu does
not inspect physical extent ownership.

## Freshness and resource use

Each command snapshots indexed names and file identities, then checks those
names against the live filesystem. A fresh name may be absent from the
selection until the watcher catches up. A stale index can miss candidate
sizes or files. For a fresh inventory, wait for the watcher or run `scan`
while the watcher is stopped. Use `--require-live` to reject offline indexes.
The JSON `generation` and `index_state` identify the starting snapshot.

An exit code of 0 means the selected workload completed. An exit code of 2
and `complete: false` mean the report is partial. Check `skipped`, inspect
`flashdu status`, and refresh the index before relying on the result.
A stale selected alias makes the associated reclaim estimate unverifiable,
so the entire identity is omitted. Duplicate detection can use another
valid selected alias. Exit code 1 indicates a command or data error.
Do not treat the output from a failed invocation as a complete report.

Both commands require Linux `openat2` support (kernel 5.6 or newer).
Fingerprinting also requires `/proc/self/fd` and permission to read the
candidates. Flashdu requests `O_NOATIME` when possible. The filesystem can
update access times on ordinary reads. SHA-256 runs through a reusable
256 KiB buffer and reads the logical bytes of each candidate, including
sparse holes. SQLite can spill private temporary records and sort indexes
to local disk. Scratch space scales with selected names and fingerprints.
The persistent index is opened read-only and its snapshot is released
before hashing. These reports can take much longer than a cached summary.
