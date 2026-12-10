#!/usr/bin/env python3
"""Measure what the borrow checker costs on a fixed corpus.

    python3 scripts/bench_borrow_check.py build/ironc [--runs N] [--markdown]

The corpus is the two standard-library fixtures (every module imported) and
every program under examples/. For each file it runs `ironc check` four
ways and reports the median over N runs:

    off        no borrow checking: the total time of the check
    no cache   --borrow-check=on --no-borrow-cache
    cold       --borrow-check=on with an empty cache directory
    warm       --borrow-check=on with the cache the cold run wrote

A program below IRON_BORROW_CACHE_MIN_FUNCS functions keeps no table, so
its cold and warm runs are runs without one ("Table: no").

For the three checked runs it reports the time of the borrow pass itself
(what IRON_BORROW_TRACE=1 prints, which is CPU time) and the total wall
time of the process.
"""
import argparse
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TRACE = re.compile(r"borrow-check: ([0-9.]+) ms \(summaries ([0-9.]+) ms\), (\d+) analyzed, (\d+) loaded")


def corpus():
    files = [REPO / "tests/integration/borrow_stdlib/all_modules.iron",
             REPO / "tests/integration/borrow_stdlib/raylib.iron"]
    files += sorted((REPO / "examples").rglob("*.iron"))
    return [f for f in files if f.exists()]


def run(ironc, path, extra, env):
    started = time.perf_counter()
    p = subprocess.run([ironc, "check", *extra, str(path)], capture_output=True, text=True, env=env)
    wall = (time.perf_counter() - started) * 1000.0
    m = TRACE.search(p.stderr)
    return wall, (float(m.group(1)) if m else None), (int(m.group(3)) if m else None), \
        (int(m.group(4)) if m else None), p.returncode


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--runs", type=int, default=9)
    ap.add_argument("--markdown", action="store_true")
    ap.add_argument("--max-pass-ms", type=float, default=None,
                    help="fail if any uncached borrow pass takes longer (median)")
    ap.add_argument("--pass-ms-per-function", type=float, default=0.0,
                    help="raise --max-pass-ms by this many milliseconds per analyzed function, "
                         "so the limit follows the size of what a program imports")
    ap.add_argument("--max-share", type=float, default=None,
                    help="fail if the uncached pass exceeds this share of the unchecked "
                         "check, summed over the corpus")
    ap.add_argument("--max-warm-ratio", type=float, default=None,
                    help="fail if the warm pass exceeds this multiple of the uncached pass, "
                         "summed over the corpus")
    ap.add_argument("--max-cold-ratio", type=float, default=None,
                    help="fail if the cold pass exceeds this multiple of the uncached pass, "
                         "summed over the corpus")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    env = dict(os.environ, IRON_BORROW_TRACE="1")
    rows = []
    for f in corpus():
        work = tempfile.mkdtemp(prefix="borrow-bench-")
        cache = os.path.join(work, "cache")
        on = ["--borrow-check=on"]
        off, nocache, cold, warm = [], [], [], []
        analyzed = loaded = None
        rc = 0
        for _ in range(args.runs):
            off.append(run(ironc, f, [], env)[0])
            w, p, _, _, rc = run(ironc, f, on + ["--no-borrow-cache"], env)
            nocache.append((w, p))
            shutil.rmtree(cache, ignore_errors=True)
            w, p, analyzed, _, _ = run(ironc, f, on + ["--borrow-cache-dir=" + cache], env)
            cold.append((w, p))
            w, p, _, loaded, _ = run(ironc, f, on + ["--borrow-cache-dir=" + cache], env)
            warm.append((w, p))
        shutil.rmtree(work, ignore_errors=True)
        med = statistics.median

        def pm(xs):
            vals = [p for _, p in xs if p is not None]
            return med(vals) if vals else float("nan")

        rows.append({
            "file": str(f.relative_to(REPO)), "rc": rc,
            "off": med(off),
            "nocache_pass": pm(nocache), "nocache_wall": med([w for w, _ in nocache]),
            "cold_pass": pm(cold), "cold_wall": med([w for w, _ in cold]),
            "warm_pass": pm(warm), "warm_wall": med([w for w, _ in warm]),
            "functions": analyzed, "loaded": loaded,
        })

    if args.markdown:
        print("| Program | Functions | Table | Check, off | Pass, no cache | Pass, cold | Pass, warm | Check, on (no cache) |")
        print("|---|---|---|---|---|---|---|---|")
        for r in rows:
            table = "yes" if r["loaded"] else "no"
            print(f"| `{r['file']}` | {r['functions']} | {table} | {r['off']:.1f} | {r['nocache_pass']:.2f} | "
                  f"{r['cold_pass']:.2f} | {r['warm_pass']:.2f} | {r['nocache_wall']:.1f} |")
    else:
        for r in rows:
            print(r)
    tot_off = sum(r["off"] for r in rows)
    tot = {k: sum(r[k] for r in rows) for k in ("nocache_pass", "cold_pass", "warm_pass")}
    share = tot["nocache_pass"] / tot_off if tot_off else 0.0
    print(f"\ntotal: check off {tot_off:.1f} ms; pass no cache {tot['nocache_pass']:.2f} ms "
          f"({share * 100:.1f}% of the unchecked check), cold {tot['cold_pass']:.2f} ms, "
          f"warm {tot['warm_pass']:.2f} ms")
    failed = False
    missing = [r["file"] for r in rows if r["nocache_pass"] != r["nocache_pass"] or r["rc"] != 0]
    if missing:
        print(f"FAIL: no borrow pass time, or a failed check, for {missing}", file=sys.stderr)
        failed = True
    if args.max_pass_ms is not None:
        for r in rows:
            if r["nocache_pass"] != r["nocache_pass"]:
                continue
            limit = args.max_pass_ms + args.pass_ms_per_function * (r["functions"] or 0)
            if r["nocache_pass"] > limit:
                print(f"FAIL: uncached pass {r['nocache_pass']:.2f} ms for {r['file']} "
                      f"({r['functions']} functions) > {limit:.1f} ms", file=sys.stderr)
                failed = True
    if args.max_share is not None and share > args.max_share:
        print(f"FAIL: pass share {share * 100:.1f}% > {args.max_share * 100:.1f}%", file=sys.stderr)
        failed = True
    for name, limit in (("warm", args.max_warm_ratio), ("cold", args.max_cold_ratio)):
        if limit is None or not tot["nocache_pass"]:
            continue
        ratio = tot[name + "_pass"] / tot["nocache_pass"]
        if ratio > limit:
            print(f"FAIL: {name} pass is {ratio:.2f} times the uncached pass > {limit}",
                  file=sys.stderr)
            failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
