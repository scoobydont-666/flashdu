# Search by name, purpose and size

Flashdu searches indexed names and the directory names above them. Use it to
find a checkpoint, locate old build outputs, or see which failed training
runs occupy the most space. It reads no indexed file contents and sends no
queries to a service. A search can still reveal sensitive names in terminal
output, shell history and saved JSON.

## Try a small example

With Flashdu on your PATH, create a private example tree and a separate
snapshot index. The only file in this example contains five bytes of text.

```sh
demo=$(mktemp -d)
mkdir -p "$demo/tree/training/failed-run"
printf '%s\n' demo > "$demo/tree/training/failed-run/layer1.gguf"
flashdu --db "$demo/index.db" scan "$demo/tree"
flashdu --db "$demo/index.db" search "Which failed training runs consume the most storage?"
flashdu --db "$demo/index.db" search "model weights" --min-bytes 5 --json
```

The first search returns the `failed-run` directory. The second returns
`layer1.gguf` because the built-in vocabulary connects `gguf` with both
`model` and `weights`. The search cannot verify that this file contains model
weights. The `matched` field explains which terms produced the match.

For a watcher indexing your home directory, restrict a search to one project
with `--scope`. Replace the directory below with one inside your index.

```sh
flashdu search "largest failed training runs" --scope "$HOME/training" --top 10 --require-live --json
```

A scope includes that indexed path and its descendants. An absent path
inside the indexed root returns an empty result. A scope outside the root
is an error. Leaving out `--scope` searches the whole index.

## How results are ranked

Flashdu splits words at ASCII punctuation and whitespace, folds ASCII letters
to lowercase and removes common filler words. It treats non-ASCII bytes as
part of a word. It does no Unicode case folding or accent normalization.
A query needs between 1 and 32 distinct meaningful terms.

Each term gets a set of alternatives from built-in groups such as model
formats, caches, archives, logs, datasets and images. A result must match
every group somewhere in the path relative to the indexed root. At least
one term or alternative must match the entry's own name. A generic
`output.bin` inside a matching directory may therefore be absent, even
when its parent appears. The root itself is excluded.

| Control | Effect |
| --- | --- |
| Default ranking | Highest score first, then allocated bytes, then path |
| `largest`, `biggest` or `most` in the query | Largest allocation first, then score, then path |
| `--min-bytes N` | Require at least N apparent bytes, including descendants for directories. The default is zero |
| `--top N` | Return at most N results. The default is 20 |
| `--json` | Return an array with path, kind, allocated and apparent bytes, score and matched terms |

A match in the entry name earns four points. A match only in an ancestor earns
one point. A literal match earns two more points. Each term contributes its
best match. Results can overlap through nested directories or hard links.
Use a directory summary for its total instead of adding search results.
Invalid UTF-8 is replaced for display and retained as raw bytes in `path_hex`
in JSON.

## Add a local vocabulary

Continue in the same shell as the first example. The following small text
file puts the word `parameters` close to `gguf` and far from `txt`.

```sh
cat > "$demo/words.vec" <<'VECTORS'
3 2
parameters 1 0
gguf 1 0.02
txt 0 1
VECTORS
flashdu --db "$demo/index.db" search parameters --vectors "$demo/words.vec" --json
```

The result includes `parameters=gguf`. These example vectors demonstrate
the file format. Use a vocabulary trained for your domain for real searches.

The first line declares the row count and dimension count. Each remaining
line gives one token and that many finite numbers with nonzero vector length.
Use lowercase single-word tokens up to 256 bytes and 1 to 16,384 dimensions.
At least one meaningful query term must appear in the vocabulary.
Flashdu adds up to eight neighbors per matched term whose cosine similarity
is at least 0.65. Similarity selects alternatives. The same ranking rules
then apply to all alternatives.

The command reads the supplied vector file twice and reacquires the index
snapshot afterward. Use a stable local file. Large vocabularies can dominate
search time. Flashdu does not persist these vectors or embed file contents.

## Index freshness

Search requires SQLite FTS5 and an index built by a search-capable Flashdu
writer. Start `watch` or run `scan` to populate an older index. A full build
indexes names in batches. Thereafter the watcher updates the search index and
directory graph in the same SQLite transaction. A rename changes the affected
name and results resolve its current ancestors.

A one-time scan remains a snapshot. Other cached states such as a stopped or
stale watcher generate a warning on standard error. Use `--require-live` when
the command must fail without a ready watcher. Check `flashdu status` for
coverage errors and pending repairs.
