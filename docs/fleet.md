# Fleet totals and HIVE evidence

Use `report` to summarize one indexed root, `fleet` to combine current reports,
and `hive` to turn one committed report into a graph record. The commands write
to standard output. You choose where to store the results and whether to share
them.

## Produce a local report

Start with a running watcher and Flashdu on your PATH. Use the same
`FLASHDU_DB` setting as the watcher, or pass an explicit database to
`flashdu --db FILE report`. This example saves one report in a private
temporary directory and immediately checks it.

```sh
evidence=$(mktemp -d)
flashdu report --node node-a --require-live > "$evidence/node-a.json"
flashdu fleet --max-age 120 "$evidence/node-a.json"
```

A healthy single-node response has `complete` set to true and `online` equal
to one. Its `allocated` and `items` totals match the report. A report without
`--require-live` can also describe a stopped watcher or an offline scan.
Fleet totals exclude those states.

The `flashdu/v1` report contains the node ID, export time in Unix milliseconds,
watcher heartbeat in Unix seconds, state, generation, coverage error count,
allocated and apparent bytes, and distinct item count. Filesystem capacity,
available bytes and estimated seconds until full can be null. Capacity
describes the whole filesystem. Indexed allocation describes the selected
root. See [forecast assumptions](timeline.md) before relying on an estimate.

Reports omit indexed paths and file contents. They still disclose a node
identifier, storage usage and timing. The default identifier is the system
hostname. Use `--node` for a stable pseudonym when saving reports. Identifiers
accept 1 to 253 ASCII letters, digits, dots, underscores and hyphens, with no
leading hyphen. Protect saved reports and their history.

## Combine files or query SSH aliases

Use one unique ID per input root. Flashdu sums each included root's
allocation and item count. Overlapping roots and shared storage can count
the same files more than once. Flashdu cannot deduplicate across machines.

```sh
flashdu fleet --max-age 60 node-a.json node-b.json
flashdu fleet --host worker-a --host worker-b
```

The first command expects two fresh local reports. Inputs must be regular
files up to 64 KiB each. A symlink in place of the report file is rejected.
Local files and repeated `--host` arguments can be combined.

The second command requires configured SSH aliases, verified host keys and
noninteractive access to each remote account. Flashdu runs `flashdu report`
on each host in parallel. Make sure that command is on the remote PATH and
the remote account uses the intended default database. A local `--db` or
`--node` setting does not select a remote database or rename a remote node.
Use exported files for custom node names or additional roots on one host.

SSH uses batch mode, strict host key checking, a five-second connection
timeout, no TTY, no agent forwarding and cleared forwarding requests. Each
remote command has a 15-second deadline and a 64 KiB response limit. SSH
aliases follow the same character rules as node IDs. Only use trusted
reports and SSH configurations. A valid report is a self-reported
observation, with no signature proving the data came from that host.

## Decide whether to trust the total

Parse the complete output as one `flashdu-fleet/v1` JSON document.
Embedded reports may span several lines. Check `complete` before using
`allocated` or `items`. Inspect `errors` and each node's `included` flag when
the result is partial. The following checks apply to each report.

- The schema and field types must match. Unknown fields, duplicate keys and
  inconsistent capacity values cause rejection.
- A node ID must be unique. Duplicate IDs exclude every report for that ID.
- The writer must report `ready`, a positive generation and zero coverage
  errors.
- Both the export and the heartbeat must be within `--max-age`, which
  defaults to 120 seconds. The heartbeat can precede export by at most
  30 seconds. The exporter clock may be up to five seconds ahead of the
  collector, and the heartbeat may be up to five seconds ahead of export.

A complete collection exits with code 0. A partial collection exits with
code 2 and returns totals for admitted nodes. An invalid command or fatal
error exits with code 1. Synchronize host clocks and check each host's
`flashdu status` before interpreting an exclusion as missing storage.
For time-series monitoring, see the [Prometheus and Grafana integration](../integrations/observability/README.md).

## Export one committed observation for HIVE

Continue in the same shell as the local example. The following commands
create a separate local Git repository inside the temporary directory.
They require a configured Git author identity. Only the individual report
is committed. Review it before committing, especially if you adapt these
commands to a shared repository.

```sh
(
  set -e
  cd "$evidence"
  git init -q
  git add -- node-a.json
  git commit -qm "Record node-a storage observation"
  sha=$(git rev-parse --verify HEAD)
  flashdu hive --repo storage-observations --commit "$sha" node-a.json > graph.json
  git --no-replace-objects cat-file blob "$sha:node-a.json" | sha256sum
)
```

Compare the printed digest with `deltas[0].body_sha256` in
`$evidence/graph.json`. Flashdu reads the blob from the requested commit.
Working-tree edits after the commit have no effect. Use a single
`flashdu/v1` report as input. A combined fleet result is a different schema.

Run the export from the Git repository. Pass a repository ID that follows
the node ID rules, a full lowercase 40- or 64-digit hexadecimal commit ID,
and a normalized repository-relative report path. Branch names, abbreviated
hashes, absolute paths and parent traversal are rejected. Use UTF-8 paths
without colons or line breaks and avoid names beginning with two dots.
The repository ID labels the evidence. Flashdu does not verify it against
a remote Git URL.

The `hive-graph/v1` JSON contains one `storage_observation` entity, the commit
SHA, the committed report path, its line range and digest, and evidence URIs.
The entity ID depends on repository ID, commit, report path and node ID.
The export preserves a historical observation even when the fleet freshness
window has passed. It neither pushes the commit nor sends anything to HIVE.
Review the generated JSON and import it through your chosen HIVE workflow.
