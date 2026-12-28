# Linux event coverage

By default Flashdu uses inotify for directory changes. Add fanotify when a file inside
the indexed tree also has a name elsewhere on the same mount. A write through
that other name can escape every directory watch in the tree. The mount
notification lets Flashdu refresh the indexed inode in the next batch.

## Check the actual host

Run the probe as the same user and in the same environment as the watcher.
The optional directory defaults to the working directory.

```sh
flashdu kernel "$HOME" --json
```

The probe opens temporary kernel objects, tests each one and closes it. No
Flashdu database is required. A valid report exits successfully even if a
feature is unavailable. An invalid directory or invocation fails.

| JSON field | Operation that must succeed |
|---|---|
| `inotify` | Add one directory watch on the specified root |
| `fanotify_mount` | Initialize a notification group and install a write mark on the containing mount |
| `fanotify_filesystem` | Install one filesystem mark and identify the root by handle |
| `ebpf_map` | Create an unpinned one-entry array map, update its counter and read it back |

For failures, consult the corresponding `*_stage` and numeric `*_errno` fields.
For example, `fanotify_errno=1` denotes `EPERM`. A mount mark normally needs
`CAP_SYS_ADMIN`. Flashdu never requests additional privileges. An available
eBPF map establishes map access only. Loading a program and attaching to a
tracepoint have separate requirements.

## Watch a large directory tree with a single mark

```sh
flashdu watch /data --fanotify-fs
flashdu status --json
```

On supported Linux filesystems, this mode places one `FAN_MARK_FILESYSTEM`
mark and maps parent directory handles to indexed IDs. It avoids consuming an
inotify watch per directory. It still needs memory for those identities and
receives traffic from the whole filesystem. Flashdu discards names outside the
indexed tree. Use this only where the watcher is already authorized for that
scope. The shipped services retain their restricted capabilities and use
inotify. Flashdu never raises its own privileges.

Look for `fanotify_fs_active=1`, `watches=0` and a nonzero
`fanotify_fs_directories` in a ready watcher. Compare `fanotify_fs_hits` with
`fanotify_fs_events` to estimate irrelevant traffic. Unsupported marks fall
back to inotify at startup. Identity failures, overflow or a lost stream
trigger a fresh traversal with inotify. Inspect `fanotify_fs_errno`,
`fanotify_fs_overflows` and the resulting coverage state. A restart retries
the mark. The separate `--fanotify` option below can be combined with this mode
to cover writes through aliases elsewhere on the mount.

## Enable write hints

```sh
flashdu watch "$HOME" --fanotify
```

In a second shell, inspect `flashdu status --json`. If the mark is unavailable,
the watcher prints a warning once and continues using inotify. The default
watch mode never requests fanotify. No watch mode invokes eBPF.

| State field | Interpretation |
|---|---|
| `fanotify_active` | 1 when the writer last published an active mark. Also check the writer state and heartbeat. |
| `fanotify_errno` | 0 in default mode or while active. A nonzero value explains why the option fell back. |
| `fanotify_events` | Write or writable-close records from other processes, including unrelated activity on this mount |
| `fanotify_hits` | Indexed inodes newly queued for a metadata recheck, after coalescing |
| `fanotify_overflows` | Queue overflow records observed during this writer process |

Counters are snapshots at publication time. Unrelated events alone do not
publish new generations. The watcher uses a notification-only group for
`FAN_MODIFY` and `FAN_CLOSE_WRITE`. The kernel can supply descriptors for
unrelated files anywhere on the same mount. Flashdu ignores its own writes,
checks file metadata with `fstat` and closes each event descriptor. It never
reads payloads or resolves outside names in this path. A device and inode
match against an indexed file queues a recheck through an existing in-tree
name. Directory changes and moves still use the inotify path.

A failed live stream or queue overflow disables the supplement for the rest
of the process and requests a reconciliation. Restart the watcher to retry
the feature. Keep periodic reconciliation enabled for normal use. A mark on
one mount cannot account for other mounts, remote changes or every write
through memory mappings. Busy mounts can add work even if only a small
subdirectory is indexed. Measure the tradeoff on the intended filesystem.

## Validate on a target system

```sh
python3 tests/kernel.py
```

The test creates a private tree and an external hard link on the same mount.
It disables scheduled rescans and checks that unrelated traffic and readers
leave the generation unchanged. When the probe succeeds, an external write
must change the indexed total and increment the hit counter without a manual
rescan. On hosts that deny the mark, the test verifies fallback, explicit
reconciliation and ordinary inotify updates. A separate compiled fixture
feeds synthetic fanotify records to the production parser and checks
coalescing, descriptor cleanup and overflow recovery without privileges.
The fixture does not establish live kernel delivery.

## Optional eBPF experiment

On a host already authorized to trace writeback events and equipped with
bpftrace, run the following during a repeatable workload.

```sh
bpftrace extras/kernel/writeback.bt
```

The script counts three system-wide kernel writeback tracepoints in
approximately one-second intervals. Stop with Ctrl-C. It collects no field
values, filenames, process identifiers, syscall arguments or file contents.
These aggregates measure background writeback activity across the host.
Compare quiet and busy periods against the watcher's change latency.
Event counts cannot be converted into directory sizes or used as a journal.
No Flashdu component depends on the script or changes host tracing policy.

## Interface references

* [Linux fanotify event format and limitations](https://man7.org/linux/man-pages/man7/fanotify.7.html)
* [Linux mount marks](https://man7.org/linux/man-pages/man2/fanotify_mark.2.html)
* [Kernel BPF array maps](https://docs.kernel.org/bpf/map_array.html)
* [Linux writeback tracepoints](https://codebrowser.dev/linux/linux/include/trace/events/writeback.h.html)
* [bpftrace language reference](https://bpftrace.org/docs/release_024/language)
