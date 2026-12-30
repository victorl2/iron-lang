#!/usr/bin/env python3
"""Measures the programs build.sh made and prints a Markdown table.

For each cell: both programs must print the same digest of the values they
read. Then ROUNDS rounds, each running both, in an order that turns round
every time; the times are medians, of the wall clock and of the processor
(user and system). --count adds the instructions counted by callgrind (Linux)
and, beside them, how many times fewer than SQLite's: Iron's here, and
Blood's in its own published receipt.

usage: measure.py DIR [--rounds N] [--only CELL] [--count]
"""
import argparse
import os
import platform
import re
import resource
import statistics
import subprocess
import sys
import tempfile
import time

# Instructions, Blood's and SQLite's, in results/v0.0.17/bsqlite.json of
# Blood's benchmark repository. Its database for the join is another one
# (see README.md), so that cell has none.
PUBLISHED = {
    "img_pk_scatter_1": (720762468, 653143798),
    "del_ro_count": (433902263, 498320793),
    "del_ro_sum": (1212920515, 1770316034),
    "del_ro_filt_agg": (1071658193, 1347341314),
    "del_ro_group_by": (778634447, 2327483815),
    "top10": (1104878041, 1015180784),
    "order_by_10k": (870874572, 716590045),
    "in_subq_100k": (975582715, 1306176180),
    "join_10k_1k": None,
    "indexed_eq_100": (567108313, 447951552),
}


def run(command):
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter()
    done = subprocess.run(command, stdout=subprocess.PIPE, check=True)
    wall = time.perf_counter() - start
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu = after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime
    return wall, cpu, re.search(rb"digest=(\w+)", done.stdout)[1]


def callgrind(command):
    with tempfile.TemporaryDirectory() as directory:
        done = subprocess.run(["valgrind", "--tool=callgrind", f"--callgrind-out-file={directory}/out"] + command,
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, check=True)
    return int(re.search(r"Collected : (\d+)", done.stderr)[1])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("dir")
    parser.add_argument("--rounds", type=int, default=20)
    parser.add_argument("--only", default="")
    parser.add_argument("--count", action="store_true", help="count instructions with callgrind (Linux)")
    args = parser.parse_args()
    fixtures = os.path.join(args.dir, "fixtures")
    before = os.getloadavg()[0]
    head = "| cell | wall, SQLite | wall, Iron | processor, SQLite | processor, Iron | SQLite / Iron |"
    line = "|---|---:|---:|---:|---:|---:|"
    if args.count:
        head += " instructions, SQLite | instructions, Iron | SQLite / Iron | SQLite / Blood, published |"
        line += "---:|---:|---:|---:|"
    print(head)
    print(line)
    for cell, published in PUBLISHED.items():
        if args.only and args.only != cell:
            continue
        sides = {"sqlite": [os.path.join(args.dir, "bin", "cells-sqlite"), fixtures, args.dir, cell],
                 "iron": [os.path.join(args.dir, "bin", "cells-iron"), fixtures, cell]}
        digests = {side: run(command)[2] for side, command in sides.items()}
        if digests["sqlite"] != digests["iron"]:
            sys.exit(f"{cell}: the two programs read different values")
        walls = {side: [] for side in sides}
        cpus = {side: [] for side in sides}
        for number in range(args.rounds):
            for side in (("sqlite", "iron") if number % 2 == 0 else ("iron", "sqlite")):
                wall, cpu, _ = run(sides[side])
                walls[side].append(wall)
                cpus[side].append(cpu)
        w = {side: statistics.median(walls[side]) * 1e3 for side in sides}
        c = {side: statistics.median(cpus[side]) * 1e3 for side in sides}
        row = (f"| {cell} | {w['sqlite']:.0f} ms | {w['iron']:.0f} ms | {c['sqlite']:.0f} ms | {c['iron']:.0f} ms "
               f"| {w['sqlite'] / w['iron']:.2f} |")
        if args.count:
            n = {side: callgrind(command) for side, command in sides.items()}
            theirs = f"{published[1] / published[0]:.2f}" if published else "-"
            row += (f" {n['sqlite'] / 1e6:,.0f} M | {n['iron'] / 1e6:,.0f} M "
                    f"| {n['sqlite'] / n['iron']:.2f} | {theirs} |")
        print(row, flush=True)
    print(f"\n{platform.system()} {platform.machine()}, {args.rounds} rounds, load {before:.1f} before and "
          f"{os.getloadavg()[0]:.1f} after")


if __name__ == "__main__":
    main()
