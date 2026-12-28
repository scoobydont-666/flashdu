#!/usr/bin/env python3
"""Run independent filesystem state-machine trials. Reproduce with --start SEED --seeds 1."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import sys


def trial(seed):
    result = subprocess.run(
        [sys.executable, str(Path(__file__).with_name("churn.py")), "Churn.test_seeded_batches"],
        env=dict(os.environ, FLASHDU_CHURN_SEED=str(seed), FLASHDU_CHURN_CRASH="1"),
        capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f"Reproduce with python3 tests/fuzz.py --start {seed} --seeds 1\n"
                           f"{result.stdout}{result.stderr}")
    return seed


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--start", type=int, default=8120)
    parser.add_argument("--seeds", type=int, default=50)
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    args = parser.parse_args()
    if min(args.seeds, args.jobs) < 1:
        parser.error("seeds and jobs must be positive")
    with ThreadPoolExecutor(args.jobs) as pool:
        for i, seed in enumerate(pool.map(trial, range(args.start, args.start+args.seeds)), 1):
            print(f"trial {i}/{args.seeds}, seed {seed} passed", flush=True)
