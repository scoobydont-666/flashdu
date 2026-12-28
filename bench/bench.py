#!/usr/bin/env python3
"""Measure a fresh local flashdu daemon and whole-process CLI reads against GNU du.

Run from the project root with python3 bench/bench.py --json. Use --tmpdir to
place the fixture and database on the local filesystem of interest. No root
privileges or cache flushes. Results are warm-cache measurements.
For versions of GNU du that count directory sizes with -b, apparent-size
comparisons subtract directory st_size. Allocated comparisons are unmodified.
"""
import argparse
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

BATCH_MS = 100
POLL_SEC = 0.010
LEAF_FILES = 100
BLOCK = b"x" * 4096


def positive(text):
    n = int(text)
    if n < 1:
        raise argparse.ArgumentTypeError("must be a positive integer")
    return n


def distribution(samples):
    """Milliseconds. p95 is nearest rank, median averages the two middle values."""
    ordered = sorted(samples)
    return {
        "samples": len(samples),
        "p50_ms": round(statistics.median(ordered), 3),
        "p95_ms": round(ordered[math.ceil(0.95 * len(ordered)) - 1], 3),
        "max_ms": round(ordered[-1], 3),
    }


def elapsed_ms(start):
    return (time.perf_counter_ns() - start) / 1_000_000


def make_tree(root, count):
    root.mkdir()
    first = None
    for batch in range(0, count, LEAF_FILES):
        index = batch // LEAF_FILES
        leaf = root / f"g{index // 32:04d}" / f"d{index % 32:02d}"
        leaf.mkdir(parents=True)
        for i in range(batch, min(count, batch + LEAF_FILES)):
            path = leaf / f"file-{i:08d}"
            if i == 0:
                first = path
            if i % 16 == 0:
                path.write_bytes(BLOCK)
            else:
                path.touch()
    burst = root / "burst"
    burst.mkdir()
    return first, burst


def memory(pid):
    with open(f"/proc/{pid}/status", encoding="ascii", errors="replace") as f:
        stats = {k: v for k, _, v in (line.partition(":") for line in f)}
    return {"rss_bytes": int(stats["VmRSS"].split()[0]) * 1024,
            "peak_rss_bytes": int(stats["VmHWM"].split()[0]) * 1024}


def storage(directory):
    # The daemon is still running. Count each database, journal and lock file.
    files = {}
    for path in sorted(directory.rglob("*")):
        try:
            if path.is_file():
                stat = path.stat()
                files[str(path.relative_to(directory))] = {
                    "logical_bytes": stat.st_size, "allocated_bytes": stat.st_blocks * 512}
        except FileNotFoundError:
            continue  # A transient journal may have been unlinked.
    return {"files": files, "logical_bytes": sum(v["logical_bytes"] for v in files.values()),
            "allocated_bytes": sum(v["allocated_bytes"] for v in files.values())}


def read_size(cmd):
    start = time.perf_counter_ns()
    output = subprocess.check_output(cmd, timeout=120)
    duration = elapsed_ms(start)
    try:
        value = int(output.split(b"\t", 1)[0])
    except ValueError as e:
        raise RuntimeError(f"Expected a single byte count from {cmd!r}, got {output!r}") from e
    return value, duration


def check_running(proc):
    if proc.poll() is not None:
        raise RuntimeError(f"watch exited unexpectedly with code {proc.returncode}")


def wait_ready(proc, command):
    deadline = time.monotonic() + 600
    while True:
        check_running(proc)
        response = subprocess.run(command + ["status", "--json"],
                                  timeout=10, capture_output=True)
        if response.returncode == 0 and json.loads(response.stdout)["state"] == "ready":
            return
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Daemon never reached ready: {response!r}")
        time.sleep(POLL_SEC)


def observed(proc, cmd, expected, timeout=30):
    deadline = time.monotonic() + timeout
    while True:
        check_running(proc)
        got, _ = read_size(cmd)
        if got == expected:
            return time.perf_counter_ns()
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Stale result from {cmd!r}: {got}, wanted {expected}")
        time.sleep(POLL_SEC)


def measure(args, temp, du, result):
    root, state = temp / "tree", temp / "state"
    state.mkdir()
    probe, burst = make_tree(root, args.files)
    command = [str(args.binary.resolve()), "--db", str(state / "index.db")]
    allocated = command + ["-s", "-B1", str(root)]
    apparent = command + ["-sb", str(root)]
    reference = [du, "-sx", "-B1", str(root)]
    reference_apparent = [du, "-sbx", str(root)]
    # GNU du versions differ on whether directory st_size counts with -b.
    count_dir_bytes = read_size([du, "-sbx", str(burst)])[0] != 0
    result["environment"]["du_counts_directory_sizes"] = count_dir_bytes
    result["environment"]["apparent_du_adjustment"] = (
        "subtract directory st_size to match GNU du 9.7" if count_dir_bytes else "none")

    def parity():
        blocks, _ = read_size(reference)
        logical, _ = read_size(reference_apparent)
        if count_dir_bytes:
            # Directory sizes can change after creates/deletes. Recompute only
            # when checking parity, never inside a timing sample.
            logical -= sum(os.stat(d).st_size for d, _, _ in os.walk(root))
        for fast, expected in ((allocated, blocks), (apparent, logical)):
            got, _ = read_size(fast)
            if got != expected:
                raise RuntimeError(f"Parity failure for {fast!r}: {got}, GNU du {expected}")
        return blocks, logical

    start = time.perf_counter_ns()
    proc = subprocess.Popen(command + ["watch", str(root), "--batch-ms", str(BATCH_MS)],
                            stdout=subprocess.DEVNULL)
    try:
        wait_ready(proc, command)
        build_ms = elapsed_ms(start)
        result["initial"] = {
            "start_to_ready_ms": round(build_ms, 3),
            "files_per_second": round(args.files * 1000 / build_ms),
            "daemon": memory(proc.pid), "storage": storage(state)}
        _, expected = parity()  # warm both query paths before timing either
        samples = {"flashdu": [], "du": []}
        for i in range(args.queries):
            check_running(proc)
            pair = [("flashdu", allocated), ("du", reference)]
            if i % 2:
                pair.reverse()
            values = []
            for name, cmd in pair:
                size, ms = read_size(cmd)
                samples[name].append(ms)
                values.append(size)
            if values[0] != values[1]:
                raise RuntimeError(f"Warm query {i} disagreed: {values!r}")
        result["warm_allocated_summary"] = {
            "allocated_bytes": values[0], "apparent_bytes": expected,
            "flashdu": distribution(samples["flashdu"]), "du": distribution(samples["du"]),
            "median_speedup": round(statistics.median(samples["du"]) /
                                    statistics.median(samples["flashdu"]), 2)}

        # Avoid running du inside a latency sample. Appending leaves the parent
        # directory unchanged, so we know the exact expected apparent byte delta.
        changes = []
        for _ in range(args.changes):
            start = time.perf_counter_ns()
            with probe.open("ab") as f:
                f.write(BLOCK)
            expected += len(BLOCK)
            seen = observed(proc, apparent, expected)
            changes.append((seen - start) / 1_000_000)
        result["append_to_visible"] = distribution(changes)
        allocated_total, _ = parity()

        # The file already exists. No other path changes. Use the actual block
        # delta rather than assuming the filesystem allocates exactly 64 KiB.
        payload = BLOCK * 16
        previous = probe.stat().st_blocks * 512
        other_bytes = allocated_total - previous
        changes = []
        for i in range(max(10, args.changes)):
            start = time.perf_counter_ns()
            probe.write_bytes(b"" if i % 2 == 0 else payload)
            current = probe.stat().st_blocks * 512
            if current == previous:
                raise RuntimeError("Allocated-byte latency sample had no block change")
            seen = observed(proc, allocated, other_bytes + current)
            changes.append((seen - start) / 1_000_000)
            previous = current
        result["allocated_to_visible"] = distribution(changes)
        _, expected = parity()

        paths = [burst / f"f{i:04d}" for i in range(min(1000, args.files))]
        for operation in ("create", "delete"):
            start = time.perf_counter_ns()
            if operation == "create":
                for path in paths:
                    path.write_bytes(b"x")
                expected += len(paths)
            else:
                for path in paths:
                    path.unlink()
                expected -= len(paths)
            issued = time.perf_counter_ns()
            seen = observed(proc, apparent, expected)
            result["burst_" + operation] = {
                "files": len(paths),
                "start_to_visible_ms": round((seen - start) / 1_000_000, 3),
                "last_operation_to_visible_ms": round((seen - issued) / 1_000_000, 3)}
            _, expected = parity()
        check_running(proc)
        result["final"] = {"daemon": memory(proc.pid), "storage": storage(state),
                           "gnu_du_parity": True}
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise RuntimeError("watch did not stop within 15 s")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--binary", type=Path, default=Path("./flashdu"))
    p.add_argument("--files", type=positive, default=100_000)
    p.add_argument("--queries", type=positive, default=40)
    p.add_argument("--changes", type=positive, default=25,
                   help="samples per visibility test (allocated test minimum 10)")
    p.add_argument("--tmpdir", type=Path, default=Path("."),
                   help="temporary parent (default: current directory)")
    p.add_argument("--json", action="store_true", help="emit machine-readable results")
    args = p.parse_args()
    du = shutil.which("du")
    if not du or not os.access(args.binary, os.X_OK):
        p.error("build flashdu and install GNU du first")
    version = subprocess.check_output([du, "--version"], text=True).splitlines()[0]
    if "GNU coreutils" not in version:
        p.error("GNU du required")
    result = {
        "environment": {"kernel": platform.release(), "arch": platform.machine(),
                        "python": platform.python_version(), "du": version},
        "workload": {"files": args.files, "files_per_leaf": LEAF_FILES,
                     "allocated_files": (args.files + 15) // 16,
                     "bytes_per_nonempty_file": len(BLOCK),
                     "batch_ms": BATCH_MS, "poll_sleep_ms": int(POLL_SEC * 1000),
                     "query_method": "warm whole-process allocated root summary, alternating order",
                     "change_method": "4 KiB append start to apparent root summary observed via CLI",
                     "allocated_method": "alternating truncate and 64 KiB write start to allocated "
                                         "root summary observed via CLI, verified using st_blocks"}}
    with tempfile.TemporaryDirectory(dir=args.tmpdir, prefix="flashdu-bench-") as tmp:
        parent = Path(tmp).resolve()
        result["environment"]["filesystem_block_bytes"] = os.statvfs(parent).f_bsize
        result["environment"]["filesystem_type"] = subprocess.check_output(
            ["stat", "-f", "-c", "%T", str(parent)], text=True).strip()
        measure(args, parent, du, result)
    if args.json:
        print(json.dumps(result, indent=2))
        return
    print(f"{args.files:,} files   |   GNU du parity passed   |   {BATCH_MS} ms batching")
    print("Apparent GNU du adjustment:", result["environment"]["apparent_du_adjustment"])
    print("Initial indexing through ready: {start_to_ready_ms:.1f} ms "
          "({files_per_second:,} files/s)".format(**result["initial"]))
    warm = result["warm_allocated_summary"]
    for label, item in (("flashdu", warm["flashdu"]), ("du", warm["du"]),
                        ("Append to visible", result["append_to_visible"]),
                        ("Blocks to visible", result["allocated_to_visible"])):
        print(f"{label:18} n={item['samples']}  p50={item['p50_ms']:.3f} ms  "
              f"p95={item['p95_ms']:.3f} ms  max={item['max_ms']:.3f} ms")
    print(f"Median warm CLI speedup: {warm['median_speedup']}x")
    for action in ("create", "delete"):
        b = result["burst_" + action]
        print(f"Burst {action} ({b['files']} files): {b['start_to_visible_ms']} ms total, "
              f"{b['last_operation_to_visible_ms']} ms after last operation")
    for phase in ("initial", "final"):
        m, s = result[phase]["daemon"], result[phase]["storage"]
        print(f"{phase:8} daemon RSS {m['rss_bytes']:,} B, peak {m['peak_rss_bytes']:,} B, "
              f"database incl. sidecars {s['allocated_bytes']:,} B allocated")


if __name__ == "__main__":
    main()
