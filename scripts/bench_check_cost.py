#!/usr/bin/env python3
"""Measure what `ironc check` costs on programs that import large modules.

    python3 scripts/bench_check_cost.py build/ironc [--runs N]
        [--max-ms MS --ms-per-function MS] [FILE ...]

For each file it reports the median wall time of `ironc check FILE` (the
borrow checker off, as by default) and the number of functions the
program declares, its imports included (what IRON_BORROW_TRACE=1 counts
as analyzed in an uncached borrow-checked run).

With --max-ms, a file fails when its median exceeds
    (max-ms + ms-per-function * functions) * IRON_TEST_TIME_SCALE
so the limit follows the size of what a program imports and catches a
lookup that is quadratic in it (#1165), not a loaded machine. The default
files are the standard-library fixture that imports every module and a
small program that imports only `ml`.
"""
import argparse
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TRACE = re.compile(r"borrow-check: [0-9.]+ ms \(summaries [0-9.]+ ms\), (\d+) analyzed")
DEFAULT_FILES = [REPO / "tests/integration/borrow_stdlib/all_modules.iron",
                 REPO / "tests/integration/ml/check_only.iron"]


def functions(ironc, path):
    env = dict(os.environ, IRON_BORROW_TRACE="1")
    p = subprocess.run([ironc, "check", "--borrow-check=on", "--no-borrow-cache", str(path)],
                       capture_output=True, text=True, env=env)
    m = TRACE.search(p.stderr)
    return int(m.group(1)) if m else None


def check_ms(ironc, path):
    started = time.perf_counter()
    p = subprocess.run([ironc, "check", str(path)], capture_output=True, text=True)
    return (time.perf_counter() - started) * 1000.0, p.returncode, p.stdout + p.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("files", nargs="*")
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--max-ms", type=float, default=None,
                    help="fail if a check's median takes longer than this plus the per-function part")
    ap.add_argument("--ms-per-function", type=float, default=0.0,
                    help="raise --max-ms by this many milliseconds per function the program declares")
    args = ap.parse_intermixed_args()
    ironc = os.path.abspath(args.ironc)
    scale = float(os.environ.get("IRON_TEST_TIME_SCALE", "1") or 1)
    files = [Path(f) for f in args.files] or DEFAULT_FILES
    failed = False
    for f in files:
        n = functions(ironc, f)
        times = []
        rc, out = 0, ""
        for _ in range(args.runs):
            ms, rc, out = check_ms(ironc, f)
            times.append(ms)
        med = statistics.median(times)
        name = f.relative_to(REPO) if f.is_absolute() and REPO in f.parents else f
        print(f"{name}: {n} functions, check {med:.1f} ms (min {min(times):.1f})")
        if rc != 0 or n is None:
            print(f"FAIL: check of {name} failed (exit {rc}) or printed no function count\n{out[-2000:]}",
                  file=sys.stderr)
            failed = True
            continue
        if args.max_ms is not None:
            limit = (args.max_ms + args.ms_per_function * n) * scale
            if med > limit:
                print(f"FAIL: check of {name} took {med:.1f} ms ({n} functions) > {limit:.1f} ms",
                      file=sys.stderr)
                failed = True
    print("check_cost " + ("FAILED" if failed else "OK"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
