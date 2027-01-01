#!/usr/bin/env python3
"""Measures the programs build.sh made and prints a Markdown table.

For each kernel: the output of every side must be the same bytes as C's. Then
ROUNDS rounds, each running every side once, in an order that moves by one
from round to round. Wall time and processor time (user and system) are
medians; the range after the processor time holds the middle half of the
rounds. On a machine with other work the wall time is mostly waiting: compare
the processor time. Instructions come from callgrind on Linux with --count
(user mode), and from /usr/bin/time -l on macOS (all of them), where they are
the median of the timed runs. Under valgrind a program of Iron takes the
cells of a recursive enum from malloc unless IRON_CELLS=on, which is set here.

usage: measure.py BIN [--rounds N] [--only KERNEL] [--count]
"""
import argparse
import os
import platform
import re
import resource
import statistics
import subprocess
import tempfile
import time

SIZES = {"nbody": "5000000", "spectral-norm": "2500", "mandelbrot": "4000",
         "fannkuch-redux": "10", "binary-trees": "16"}
# What each side does when the result of integer arithmetic does not fit: the
# rows of the table say it, since a check costs time.
SIDES = {"iron": "iron (overflow wraps)",
         "iron-checked": "iron --check-overflow (overflow stops)",
         "blood": "blood (overflow stops)", "blood-thin": "blood-thin (overflow stops)",
         "blood-wrap": "blood, changed source (overflow wraps)",
         "blood-thin-wrap": "blood-thin, changed source (overflow wraps)",
         "c": "c (no checks)"}
MAC = platform.system() == "Darwin"


def run(command):
    """Seconds, seconds of processor time, and the instructions the system
    counted (macOS)."""
    if MAC:
        command = ["/usr/bin/time", "-l"] + command
    used = resource.getrusage(resource.RUSAGE_CHILDREN)
    start = time.perf_counter()
    done = subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, check=True)
    seconds = time.perf_counter() - start
    now = resource.getrusage(resource.RUSAGE_CHILDREN)
    cpu = now.ru_utime + now.ru_stime - used.ru_utime - used.ru_stime
    found = re.search(r"(\d+)\s+instructions retired", done.stderr)
    return seconds, cpu, int(found[1]) if found else None


def callgrind(command):
    with tempfile.TemporaryDirectory() as directory:
        done = subprocess.run(["valgrind", "--tool=callgrind", f"--callgrind-out-file={directory}/out"] + command,
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, check=True,
                              env={**os.environ, "IRON_CELLS": "on"})
    return int(re.search(r"Collected : (\d+)", done.stderr)[1])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bin")
    parser.add_argument("--rounds", type=int, default=20)
    parser.add_argument("--only", default="")
    parser.add_argument("--count", action="store_true", help="count instructions with callgrind (Linux)")
    args = parser.parse_args()
    before = os.getloadavg()[0]
    print("| kernel | side | wall | processor | / C | instructions | / C |")
    print("|---|---|---:|---:|---:|---:|---:|")
    for kernel, size in SIZES.items():
        if args.only and args.only != kernel:
            continue
        commands = {}
        for side in SIDES:
            path = os.path.join(args.bin, f"{kernel}-{side}")
            if os.path.exists(path):
                commands[side] = [path, size]
        outputs = {side: subprocess.run(c, stdout=subprocess.PIPE, check=True).stdout for side, c in commands.items()}
        for side, output in outputs.items():
            if output != outputs["c"]:
                raise SystemExit(f"{kernel}: {side} does not print what C prints")
        times = {side: [] for side in commands}
        cpus = {side: [] for side in commands}
        counts = {side: [] for side in commands}
        order = list(commands)
        for number in range(args.rounds):
            shift = number % len(order)
            for side in order[shift:] + order[:shift]:
                seconds, cpu, count = run(commands[side])
                times[side].append(seconds)
                cpus[side].append(cpu)
                if count is not None:
                    counts[side].append(count)
        if args.count and not MAC:
            counts = {side: [callgrind(c)] for side, c in commands.items()}
        wall = {side: statistics.median(times[side]) for side in commands}
        mid = {side: statistics.median(cpus[side]) for side in commands}
        half = {side: (sorted(c)[len(c) // 4], sorted(c)[len(c) * 3 // 4]) for side, c in cpus.items()}
        total = {side: statistics.median(counts[side]) if counts[side] else None for side in commands}
        for side in commands:
            instructions = f"{total[side] / 1e6:,.0f} M | {total[side] / total['c']:.3f}" if total[side] else "- | -"
            print(f"| {kernel} | {SIDES[side]} | {wall[side] * 1e3:.1f} ms | "
                  f"{mid[side] * 1e3:.1f} ms ({half[side][0] * 1e3:.0f} to {half[side][1] * 1e3:.0f}) | "
                  f"{mid[side] / mid['c']:.3f} | {instructions} |",
                  flush=True)
    print(f"\n{platform.system()} {platform.machine()}, {args.rounds} rounds, load {before:.1f} before and "
          f"{os.getloadavg()[0]:.1f} after")


if __name__ == "__main__":
    main()
