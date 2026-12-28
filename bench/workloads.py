#!/usr/bin/env python3
"""Measure path lookup, listings, hard links, watcher overhead and convergence.

The result is one JSON document. For the original whole-root microbenchmark
use bench.py. See README.md here for interpretation and reproducibility.
"""
import argparse
from contextlib import closing, contextmanager
import json
import math
import os
from pathlib import Path
import platform
import random
import re
import shutil
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import time

from bench import BLOCK, check_running, elapsed_ms, memory, positive, storage, wait_ready


def quantiles(values):
    s = sorted(values)
    return (statistics.median(s), s[math.ceil(.95 * len(s)) - 1], s[math.ceil(.99 * len(s)) - 1])


def stats(values, rng):
    """Unrounded samples in, reproducible percentile bootstrap intervals out."""
    if not values:
        raise ValueError("empty sample")
    estimates = quantiles(values)
    boot = [quantiles(rng.choices(values, k=len(values))) for _ in range(1000)]
    result = {"n": len(values), "samples_ms": [round(x, 6) for x in values]}
    for i, name in enumerate(("p50", "p95", "p99")):
        draws = sorted(row[i] for row in boot)
        result[name + "_ms"] = round(estimates[i], 6)
        result[name + "_ci95_ms"] = [round(draws[j], 6) for j in (24, 974)]
    return result


def paired_speedup(fast, baseline, rng):
    """Resample within-round pairs so startup and host noise remain paired."""
    ratio = statistics.median(baseline) / statistics.median(fast)
    draws = []
    pairs = list(zip(fast, baseline, strict=True))
    for _ in range(1000):
        f, b = zip(*rng.choices(pairs, k=len(pairs)))
        draws.append(statistics.median(b) / statistics.median(f))
    draws.sort()
    return round(ratio, 3), [round(draws[j], 3) for j in (24, 974)]


def run(cmd):
    t = time.perf_counter_ns()
    r = subprocess.run(cmd, capture_output=True, timeout=180, check=True)
    return elapsed_ms(t), r.stdout


def text_rows(output):
    rows = []
    for line in output.decode().splitlines():
        n, name = line.split("\t", 1)
        rows.append((int(n), name))
    return rows


def root_bytes(cmd):
    [(size, _)] = text_rows(run(cmd)[1])
    return size


def make_tree(tree, count):
    deep = tree.joinpath(*(f"level-{i}" for i in range(8)))
    long_name = tree / ("component-" + "x" * 62)
    buckets = [tree / f"workspace-{i:02d}" for i in range(32)]
    for directory in [deep, long_name, *buckets]:
        directory.mkdir(parents=True)
    for i in range(count):
        if i % 4 == 0:
            parent = deep
        elif i % 4 == 1:
            parent = long_name
        else:
            parent = buckets[(i // 4 * 2 + i % 2) % len(buckets)]
        name = parent / f"item-{i:08d}"
        if i % 101 == 0:
            with name.open("wb") as f:
                f.truncate(8 * 1024 * 1024)
        elif i % 31 == 0:
            name.symlink_to("missing-target")
        elif i % 7 == 0:
            name.write_bytes(BLOCK * (1 + i % 4))
        else:
            name.touch()
    (tree / "churn").mkdir()
    return deep, long_name


def make_links(tree, count):
    files, aliases = tree / "files", tree / "aliases"
    files.mkdir(parents=True)
    aliases.mkdir()
    for i in range(count):
        file = files / str(i)
        if i % 32 == 0:
            file.write_bytes(BLOCK)
        else:
            file.touch()
        os.link(file, aliases / str(i))
    moving = tree / "left" / "moving"
    moving.mkdir(parents=True)
    (moving / "marker").write_bytes(b"one")
    (tree / "right").mkdir()


@contextmanager
def watcher(args, tree, state, results):
    state.mkdir()
    database = state / "index.db"
    command = [str(args.binary.resolve()), "--db", str(database)]
    t = time.perf_counter_ns()
    proc = subprocess.Popen(command + ["watch", str(tree), "--batch-ms", str(args.batch_ms),
                                      "--rescan-sec", "0"], stdout=subprocess.DEVNULL)
    try:
        wait_ready(proc, command)
        results["build_ms"] = round(elapsed_ms(t), 3)
        results["initial_memory"] = memory(proc.pid)
        results["initial_index_bytes"] = storage(state)["allocated_bytes"]
        with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True,
                                     isolation_level=None)) as db:
            yield proc, command, db
        check_running(proc)
        status = json.loads(run(command + ["status", "--json"])[1])
        if status["state"] != "ready" or status["errors"]:
            raise RuntimeError("watch coverage changed during measurement")
        results["final_status"] = {k: status[k] for k in ("generation", "watches", "events",
                                                           "overflows", "errors", "skipped")}
        results["final_memory"] = memory(proc.pid)
        results["final_index_bytes"] = storage(state)["allocated_bytes"]
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                raise
            if proc.returncode:
                raise RuntimeError(f"watcher exit {proc.returncode}")


def check_parity(command, tree, du, counts_directory):
    size = root_bytes([du, "-sxB1", tree])
    logical = root_bytes([du, "-sbx", tree])
    if counts_directory:
        logical -= sum(os.lstat(path).st_size for path, _, _ in os.walk(tree))
    for flag, expected in (("-sB1", size), ("-sb", logical)):
        actual = root_bytes(command + [flag, tree])
        if actual != expected:
            raise RuntimeError(f"{flag} expected {expected}, got {actual}")
    return {"allocated": size, "apparent": logical}


# Competing tools are optional. Only include a speedup when a single raw-byte
# summary is both parseable and equal to the oracle on every run.
TOOLS = {
    "dua": [("--format", "bytes", "aggregate", "--no-total"),
            ("aggregate", "--format", "bytes", "--no-total"),
            ("aggregate", "--no-total")],
    "gdu": [("-n", "-c", "-p", "-s", "--no-prefix"), ("-n", "-c", "-p", "-s")],
    "dust": [("-d", "0", "-c", "-b", "-o", "b")],
    "ncdu": [("--ignore-config", "-x", "-0", "-o", os.devnull), ("-x", "-0", "-o", os.devnull)],
}


def optional_tools(names, path, required=False):
    commands, details = {}, {}
    for name in names:
        exe = shutil.which(name)
        if not exe:
            details[name] = {"status": "unavailable"}
            continue
        try:
            version = run([exe, "--version"])[1].decode(errors="replace").splitlines()
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
            version = []
        if name == "gdu" and any("coreutils" in v for v in version):
            details[name] = {"status": "GNU du alias"}
            continue
        details[name] = {"status": "unsupported options", "version": version[:1]}
        for flags in TOOLS[name]:
            # dua expands a lone directory into its immediate children.
            # A zero-block second operand keeps the root as a single input.
            cmd = [exe, *flags, path]
            if name == "dua":
                cmd.append(os.devnull)
            try:
                _, output = run(cmd)
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired):
                continue
            if required and name in ("dua", "gdu") and competitor_bytes(output, path, name) is None:
                details[name]["status"] = "unsupported byte summary"
                continue
            commands[name] = cmd
            details[name].update(status="measured", flags=flags)
            break
    if required:
        missing = [f"{name} ({details[name]['status']})" for name in names if name not in commands]
        if missing:
            raise ValueError("required benchmark tools unavailable or unsupported: " + ", ".join(missing))
    return commands, details


def competitor_bytes(output, path, tool=None):
    """Accept one byte count for exactly the requested path or its basename."""
    rows = output.splitlines()
    if tool == "dua" and len(rows) == 2:
        rows = [row for row in rows if not re.fullmatch(rb"[ \t]*0[ \t]*[bB]?[ \t]+/dev/null", row)]
    if len(rows) != 1:
        return None
    # dua prints an explicit lowercase b. gdu may print just the leaf name.
    m = re.fullmatch(rb"[ \t]*(\d{1,20})(?:[ \t]*[Bb])?[ \t]+(.+)", rows[0])
    if not m or m[2] not in (os.fsencode(path), os.fsencode(path.name)):
        return None
    return int(m[1])


def scenario(args, rng, path, command, name, totals=None):
    ordinary = name in ("root", "depth8", "long_component", "hardlink_root")
    fflags, dflags = {
        "one_level": (["-d", "1", "-B1"], ["-xd", "1", "-B1"]),
        "top20": (["--top", "20", "-B1"], ["-axd", "1", "-B1"]),
        "json": (["--json", "-s"], ["-sxB1"]),
        "all_entries": (["-a", "-B1"], ["-axB1"]),
    }.get(name, (["-sB1"], ["-sxB1"]))
    cmds = {"flashdu": command + fflags + [path], "du": [args.du, *dflags, path]}
    expected = sorted(text_rows(run(cmds["du"])[1]))
    if not expected:
        raise RuntimeError("missing oracle")
    if name == "top20":
        top = sorted((p for p in expected if p[1] != str(path)), key=lambda p: (-p[0], p[1]))[:20]
    if name == "json":
        inodes = root_bytes([args.du, "--inodes", "-sx", path])
    others = {}
    if ordinary:
        extra, others = optional_tools(args.tools, path, args.require_tools)
        cmds.update(extra)
    for cmd in cmds.values():
        run(cmd)
    modes = ["warm"] + (["external_cold"] if args.cold_hook else [])
    results = {}
    for mode in modes:
        timings = {key: [] for key in cmds}
        optional_status = {key: dict(v) for key, v in others.items()}
        keys = list(cmds)
        for sample in range(args.samples):
            offset = sample % len(keys)
            for tool in keys[offset:] + keys[:offset]:
                if mode == "external_cold":
                    subprocess.run([args.cold_hook, path, command[2]], check=True, timeout=180,
                                   stdout=subprocess.DEVNULL)
                ms, out = run(cmds[tool])
                timings[tool].append(ms)
                if tool in others:
                    number = competitor_bytes(out, path, tool)
                    if number is None and args.require_tools and tool in ("dua", "gdu"):
                        raise RuntimeError(f"unsupported byte summary from {tool} on {name}, sample {sample}")
                    if number != expected[0][0]:
                        optional_status[tool]["comparison"] = (
                            "scan only" if number is None else "different accounting")
                    continue
                if tool == "flashdu" and name == "json":
                    [row] = json.loads(out)
                    valid = (row["path"] == str(path) and row["items"] == inodes
                             and all(row[k] == v for k, v in totals.items()))
                elif tool == "flashdu" and name == "top20":
                    valid = text_rows(out) == top
                else:
                    valid = sorted(text_rows(out)) == expected
                if not valid:
                    raise RuntimeError(f"incorrect {name} result on {tool}, sample {sample}")
        metrics = {k: stats(v, rng) for k, v in timings.items()}
        ratios, intervals = {}, {}
        for tool in keys[1:]:
            if tool in optional_status:
                info = optional_status[tool]
                if info.setdefault("comparison", "allocated bytes match") != "allocated bytes match":
                    continue
            if name not in ("json", "top20"):
                ratios[tool], intervals[tool] = paired_speedup(timings["flashdu"], timings[tool], rng)
        results[mode] = {"latency": metrics, "median_speedup": ratios,
                         "speedup_ci95": intervals, "optional_baselines": optional_status}
    return results


def counters(pid):
    path = Path("/proc") / str(pid)
    row = (path / "stat").read_text().rsplit(")", 1)[1].split()
    result = {"ticks": int(row[11]) + int(row[12])}
    for line in (path / "io").read_text().splitlines():
        key, value = line.split(":")
        if key in ("syscr", "syscw", "read_bytes", "write_bytes", "cancelled_write_bytes"):
            result[key] = int(value)
    return result


def overhead(before, after, seconds):
    deltas = {k: after[k] - before[k] for k in before}
    cpu = deltas["ticks"] / os.sysconf("SC_CLK_TCK")
    return {"seconds": round(seconds, 6), "cpu_percent_one_core": round(100 * cpu / seconds, 4),
            "read_syscalls_s": round(deltas["syscr"] / seconds, 3),
            "write_syscalls_s": round(deltas["syscw"] / seconds, 3), "deltas": deltas}


def mtimes(state):
    return {p.name: p.stat().st_mtime_ns for p in state.iterdir() if p.name != "index.db-shm"}


def idle(proc, state, seconds):
    times = mtimes(state)
    before = counters(proc.pid)
    start = time.monotonic()
    time.sleep(seconds)
    check_running(proc)
    result = overhead(before, counters(proc.pid), time.monotonic() - start)
    final = mtimes(state)
    result["modified_files"] = sorted(k for k in times.keys() | final.keys() if times.get(k) != final.get(k))
    return result


def await_change(proc, query):
    limit = time.monotonic() + 30
    while time.monotonic() < limit:
        check_running(proc)
        if query():
            return
        time.sleep(.0005)
    raise RuntimeError("change is still missing after 30 seconds")


def churn(args, proc, tree, db):
    directory = tree / "churn"
    before = counters(proc.pid)
    t = time.monotonic()
    sizes = {}
    writes = 0
    while time.monotonic() < t + args.churn_sec:
        i = writes % 128
        sizes[i] = 1 + writes % 4096
        (directory / str(i)).write_bytes(BLOCK[:sizes[i]])
        writes += 1
        deadline = t + min(args.churn_sec, writes / args.writes_sec)
        time.sleep(max(0, deadline - time.monotonic()))
    end = time.monotonic()
    result = overhead(before, counters(proc.pid), end - t)
    expected = sum(sizes.values())
    await_change(proc, lambda: db.execute(
        "SELECT size FROM nodes WHERE parent=1 AND name='churn'").fetchone() == (expected,))
    result.update(writes=writes, actual_writes_s=round(writes / (end - t), 2),
                  drain_ms=round((time.monotonic()-end)*1000, 3), daemon=memory(proc.pid))
    return result


def moves(args, rng, proc, tree, db):
    locations = [tree / "left" / "moving", tree / "right" / "moving"]
    committed, internal = [], []

    def metrics():
        return {k: int(v) for k, v in db.execute(
            "SELECT k,v FROM meta WHERE k IN ('move_count','move_total_ns')")}

    def at(parent):
        return db.execute("SELECT m.size FROM nodes m JOIN nodes p ON p.id=m.parent "
                          "WHERE m.name='moving' AND p.parent=1 AND p.name=?", (parent,)).fetchone() == (3,)

    last = metrics()
    for i in range(args.samples):
        old, new = locations[i % 2], locations[(i + 1) % 2]
        t = time.perf_counter_ns()
        old.rename(new)
        await_change(proc, lambda: at(new.parent.name))
        committed.append(elapsed_ms(t))
        now = metrics()
        if "move_count" in now:
            if now["move_count"] != last.get("move_count", 0) + 1:
                raise RuntimeError("expected one change_dir call for this move")
            internal.append((now["move_total_ns"] - last.get("move_total_ns", 0)) / 1_000_000)
        last = now
    return {"rename_to_committed": stats(committed, rng),
            "change_dir": stats(internal, rng) if len(internal) == args.samples else None}


def trial(args, rng, base):
    results = {"queries": {}, "regular": {}, "links": {}}
    tree, state = base / "regular", base / "state"
    deep, long_name = make_tree(tree, args.files)
    counts_directory = root_bytes([args.du, "-sbx", tree / "churn"]) != 0
    with watcher(args, tree, state, results["regular"]) as (proc, cmd, db):
        totals = check_parity(cmd, tree, args.du, counts_directory)
        results["regular"]["before"] = totals
        for name, path in [("root", tree), ("depth8", deep), ("long_component", long_name),
                           ("one_level", tree), ("top20", tree), ("json", tree), ("all_entries", deep)]:
            results["queries"][name] = scenario(args, rng, path, cmd, name, totals)
        results["idle"] = idle(proc, state, args.idle_sec)
        results["churn"] = churn(args, proc, tree, db)
        results["regular"]["after"] = check_parity(cmd, tree, args.du, counts_directory)
    links = base / "links"
    make_links(links, args.hardlinks)
    with watcher(args, links, base / "linkstate", results["links"]) as (proc, cmd, db):
        results["links"]["before"] = check_parity(cmd, links, args.du, counts_directory)
        results["queries"]["hardlink_root"] = scenario(args, rng, links, cmd, "hardlink_root")
        results["moves"] = moves(args, rng, proc, links, db)
        results["links"]["after"] = check_parity(cmd, links, args.du, counts_directory)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=Path("./flashdu"))
    parser.add_argument("--tmpdir", type=Path, default=Path("."))
    parser.add_argument("--samples", type=positive, default=50)
    parser.add_argument("--runs", type=positive, default=1)
    parser.add_argument("--files", type=positive, default=100_000)
    parser.add_argument("--hardlinks", type=positive, default=100_000)
    parser.add_argument("--batch-ms", type=positive, default=100)
    parser.add_argument("--writes-sec", type=positive, default=100)
    parser.add_argument("--idle-sec", type=positive, default=65)
    parser.add_argument("--churn-sec", type=positive, default=10)
    parser.add_argument("--cold-hook", type=Path, help="optional trusted isolated reset executable")
    parser.add_argument("--tools", default="auto", help="auto, none or comma-separated dua,gdu,dust,ncdu")
    parser.add_argument("--require-tools", action="store_true",
                        help="require the explicit --tools list, including raw byte support for dua and gdu")
    args = parser.parse_args()
    if args.require_tools and args.tools in ("auto", "none"):
        parser.error("--require-tools needs an explicit --tools list, e.g. --tools dua,gdu")
    args.du = shutil.which("du")
    if not args.du or b"GNU coreutils" not in run([args.du, "--version"])[1]:
        parser.error("GNU du required")
    if args.cold_hook and not (args.cold_hook.is_absolute() and args.cold_hook.is_file()
                               and os.access(args.cold_hook, os.X_OK)):
        parser.error("--cold-hook needs an absolute path to an executable file")
    args.tools = list(TOOLS) if args.tools == "auto" else (
        [] if args.tools == "none" else list(dict.fromkeys(args.tools.split(","))))
    if set(args.tools) - TOOLS.keys():
        parser.error("unknown --tools option")
    if args.require_tools:
        # Probe a tiny target before spending minutes on the full fixtures.
        with tempfile.TemporaryDirectory(dir=args.tmpdir, prefix="flashdu-bench-") as probe:
            target = Path(probe).resolve()
            (target / "sample").write_bytes(BLOCK)
            try:
                optional_tools(args.tools, target, required=True)
            except ValueError as err:
                parser.error(str(err))
    info = {"schema": "flashdu-workloads/v1",
            "environment": {"kernel": platform.release(), "architecture": platform.machine(),
                            "python": platform.python_version(),
                            "filesystem": run(["stat", "-f", "-c", "%T", args.tmpdir])[1].decode().strip(),
                            "du": run([args.du, "--version"])[1].decode().splitlines()[0],
                            "flashdu": run([args.binary.resolve(), "--version"])[1].decode().strip()},
            "options": {k: v for k, v in vars(args).items() if k not in ("binary", "tmpdir", "du", "cold_hook")},
            "cold": "external hook, unverified" if args.cold_hook else "unmeasured",
            "trials": []}
    rng = random.Random(138)
    for i in range(args.runs):
        print(f"Trial {i + 1}/{args.runs}", file=sys.stderr)
        with tempfile.TemporaryDirectory(dir=args.tmpdir, prefix="flashdu-bench-") as tmp:
            info["trials"].append(trial(args, rng, Path(tmp).resolve()))
    info["between_trial_medians"] = {}
    for name, modes in info["trials"][0]["queries"].items():
        info["between_trial_medians"][name] = {}
        for mode in modes:
            medians = [t["queries"][name][mode]["latency"]["flashdu"]["p50_ms"] for t in info["trials"]]
            info["between_trial_medians"][name][mode] = {
                "values_ms": medians, "stdev_ms": statistics.stdev(medians) if len(medians) > 1 else None}
    print(json.dumps(info, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
