# Directory history and disk forecasts

Use the same database as your watcher. For example, if it indexes `/srv`, these commands show which immediate subdirectories grew in the last day, when a model cache changed, and how quickly the filesystem is running out of space.

```sh
flashdu growth /srv --since 24h --top 10
flashdu history /srv/models --since 7d --top 20
flashdu forecast /srv/models --since 7d --json
```

Every command defaults to the indexed root. You can pass multiple directory paths. Each command accepts `--json` and returns an array. All counts are bytes, item counts are distinct inodes and times are Unix milliseconds. Pass a duration such as `90s`, `30m`, `24h`, or `7d` to `--since`, or supply an absolute Unix millisecond value. Use `--require-live` when a cached view would be unacceptable.

## Read the changes

**History** shows the first known totals at the start of your window and subsequent changes in chronological order. A baseline can be older data carried forward to that start time. `--top N` keeps the latest N rows per path. The JSON fields include `path`, `at_ms`, `change`, `allocated`, `apparent` and `items`. A disappearance produces a `removed` row with zeros. If you rename a directory, its old path history ends and the new path history begins, including for descendants. Supply both paths to see both periods.

**Growth** compares the endpoints of your window for each immediate child directory. It orders signed changes from highest to lowest by allocated bytes, or by logical bytes with `--apparent-size`. Use `--top N` to keep the first N results for each parent. Negative values mean the directory shrank or disappeared. The output includes `from_ms`, `to_ms`, `allocated_before`, `allocated_after`, `delta_allocated`, `delta_apparent`, and `delta_items`. A rename between paths can appear as both a removal and an addition even if no space was freed.

Use the parent's history to measure its actual net change. Files directly in the parent affect its totals. Hard links shared by sibling directories count once in each sibling and once in the parent. Adding sibling changes can therefore give a different answer. A temporary increase that disappears before the end of a window can also have a zero net change.

## Interpret a forecast

The watcher samples available space from `fstatvfs` during full walks and on the first commit after a minute elapses. A live forecast refreshes an old reading on demand without writing. For continuous volume forecasting on quiet trees, pass `--sample-idle` to `watch`. This explicitly persists readings about once per minute during idle periods. Without that option a long gap resets the fit until there is enough fresh data. The default forecast window is 24 hours. The fitted rates use actual sample times and ordinary least squares.

| JSON field | Meaning |
| --- | --- |
| `available_bytes` | Blocks available to an ordinary user multiplied by the filesystem fragment size |
| `total_bytes` | All blocks multiplied by that size |
| `filesystem_bytes_per_second` | Decline in available space across the entire filesystem, including other users and applications |
| `root_bytes_per_second` | Increase in allocated bytes inside the indexed root |
| `directory_bytes_per_second` | Increase under the selected directory, or null without a continuous history for that directory |
| `eta_seconds`, `full_at_ms` | Time remaining from the latest sample and projected exhaustion time if the observed filesystem rate continues |

A growing model cache can coexist with increasing free space if another process deletes data. The exhaustion estimate uses the **filesystem** rate. It requires at least three valid samples spanning two minutes, a positive consumption rate and a net decline in available space. A full volume already has zero time remaining. Projections are sensitive to short bursts, cleanups and planned expansion. Check the sample count and timestamps before acting.

| Status | Interpretation |
| --- | --- |
| `insufficient_data` | The selected window has too few observations or too little elapsed time. |
| `reset` | The root, filesystem identity or capacity changed, a sample was invalid, or a gap exceeded five minutes. The new period needs more observations. |
| `unavailable` | The last measurement failed or index coverage was incomplete. |
| `stale` | The last reading is over three minutes old or over five seconds in the future. |
| `no_growth` | The observed decline and fitted trend do not both support an exhaustion estimate. |
| `growing` | Space consumption supports a projection. Times outside the signed millisecond range remain null. |
| `full` | No space was available to an ordinary user at the last measurement. |

## Storage and recovery

The first `watch` or `scan` with a timeline-capable writer adds the tables to a version 1 Flashdu index. Version 3 databases also record parent devices and migrate existing version 2 intervals. It preserves the root binding and generation. History begins with that writer's first completed observation. An older index cannot supply earlier measurements.

During event processing, temporary SQLite triggers collect the affected directory inodes. The same transaction commits the new directory totals and changed time intervals. Each interval stores the directory's device and inode, its parent's device and inode, its name and its totals. This lets a historical lookup reconstruct the parent chain valid at the requested time. Moving one directory does not require copying its whole descendant history. Full scans compare directory identities and totals, even when the scan assigns new database identifiers.

The writer checks retention during sampling about once per minute. It keeps up to 30 days of history with up to 500,000 closed directory intervals and 43,200 space readings after each sweep. It always preserves current directories and expires whole batches together. A busy writer may retain a shorter interval. History and growth use the earliest retained time by default and clip older requests to it. SQLite can reuse freed pages without immediately shrinking the database file.

The timeline reflects committed observations. Changes that cancel out inside one batch can disappear. Time spent offline is a blind spot. A rescan can establish the new state and the time it was observed, but cannot recover intermediate edits. Directory names that have been removed may remain in history until expiry, so protect the index and its backups.
