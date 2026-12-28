#!/usr/bin/env python3
"""Runs the cases of a JSON file interleaved and prints a markdown table.

usage: measure.py CASES.json [--runs 21] [--warmup 2] [--only TEXT] [--json OUT]

CASES.json is a list of {"name": ..., "check": true, "commands": [{"label":
..., "argv": [...]}, ...]}; the first command of a case is the baseline of
its ratios. Every run writes to a pipe that is read to the end, and with
"check" every command of a case must print the same bytes. The order of the
commands rotates from round to round.

Wall time, processor time and peak memory come from wait4. Instructions and
cycles are the median of three separate runs under `/usr/bin/time -l` on
macOS and `perf stat` on Linux ($PERF names the binary; user mode only), and
are left out where neither works.
"""
import argparse
import hashlib
import json
import os
import re
import statistics
import subprocess
import sys
import time


def run(argv):
    r, w = os.pipe()
    null = os.open(os.devnull, os.O_RDWR)
    t0 = time.perf_counter_ns()
    pid = os.posix_spawn(argv[0], argv, os.environ, file_actions=[
        (os.POSIX_SPAWN_DUP2, null, 0), (os.POSIX_SPAWN_DUP2, w, 1),
        (os.POSIX_SPAWN_DUP2, null, 2), (os.POSIX_SPAWN_CLOSE, r)])
    os.close(w)
    parts = []
    while True:
        b = os.read(r, 1 << 20)
        if not b:
            break
        parts.append(b)
    _, status, ru = os.wait4(pid, 0)
    wall = time.perf_counter_ns() - t0
    os.close(r)
    os.close(null)
    if status != 0:
        sys.exit(f"measure.py: {argv} ended with status {status}")
    rss = ru.ru_maxrss if sys.platform == "darwin" else ru.ru_maxrss * 1024
    return wall / 1e6, (ru.ru_utime + ru.ru_stime) * 1e3, rss, hashlib.sha256(b"".join(parts)).hexdigest()


def counters(argv):
    got = []
    for _ in range(3):
        if sys.platform == "darwin":
            p = subprocess.run(["/usr/bin/time", "-l"] + argv, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            ins = re.search(r"(\d+)\s+instructions retired", p.stderr)
            cyc = re.search(r"(\d+)\s+cycles elapsed", p.stderr)
        else:
            p = subprocess.run([os.environ.get("PERF", "perf"), "stat", "-x", " ", "-e", "instructions:u,cycles:u"] + argv,
                               stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            ins = re.search(r"^(\d+) .*instructions", p.stderr, re.M)
            cyc = re.search(r"^(\d+) .*cycles", p.stderr, re.M)
        if not ins or not cyc:
            return None, None
        got.append((int(ins[1]), int(cyc[1])))
    return statistics.median(g[0] for g in got), statistics.median(g[1] for g in got)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cases")
    ap.add_argument("--runs", type=int, default=21)
    ap.add_argument("--warmup", type=int, default=2)
    ap.add_argument("--only", default="")
    ap.add_argument("--json")
    a = ap.parse_args()
    out = []
    print(f"runs={a.runs} load={os.getloadavg()[0]:.1f}\n")
    print("| Case | Program | Wall min ms | Wall median ms | CPU median ms | Minstr | Mcycles | Peak MB | Binary KB | Baseline wall / this |")
    print("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|")
    for case in json.load(open(a.cases)):
        if a.only not in case["name"]:
            continue
        cmds = case["commands"]
        seen = [[] for _ in cmds]
        for i in range(a.warmup + a.runs):
            for k in range(len(cmds)):
                j = (i + k) % len(cmds)
                m = run(cmds[j]["argv"])
                if i >= a.warmup:
                    seen[j].append(m)
        sums = {s[3] for runs in seen for s in runs}
        if case.get("check", True) and len(sums) != 1:
            sys.exit(f"measure.py: the outputs of {case['name']} differ")
        base = None
        for c, runs in zip(cmds, seen):
            wall = [r[0] for r in runs]
            med = statistics.median(wall)
            base = base or med
            ins, cyc = counters(c["argv"])
            row = {"case": case["name"], "label": c["label"], "wall_min": min(wall), "wall_median": med, "wall_all": wall,
                   "cpu_median": statistics.median(r[1] for r in runs), "instructions": ins, "cycles": cyc,
                   "rss": statistics.median(r[2] for r in runs), "binary": os.path.getsize(os.path.realpath(c["argv"][0]))}
            out.append(row)
            big = lambda v: "-" if v is None else f"{v / 1e6:.1f}"
            print(f"| {row['case']} | {row['label']} | {row['wall_min']:.2f} | {med:.2f} | {row['cpu_median']:.2f} | {big(ins)} | {big(cyc)} "
                  f"| {row['rss'] / 1e6:.1f} | {row['binary'] / 1e3:.0f} | {base / med:.2f} |", flush=True)
    if a.json:
        json.dump(out, open(a.json, "w"), indent=1)


main()
