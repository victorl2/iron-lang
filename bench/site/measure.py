#!/usr/bin/env python3
"""Measure the two CLI tasks and the existing bench/json harness.

Run prepare.sh first. Raw times are ns. Every CLI invocation reads the same
file and must emit exactly the expected bytes. Library runs use the Iron
release's unmodified clocks. They exclude file I/O and process startup.
"""
import argparse
import csv
import json
import random
import runpy
import statistics
import subprocess
import time
from pathlib import Path

LIBRARIES = ("iron", "simdjson_dom", "yyjson", "rapidjson")
CORPORA = ("gsoc-2018", "twitter", "citm_catalog", "canada")
NEEDLE = "status=503 "
FILTER = ".[] | select(.active and .score >= 0.9) | .email"


def fixtures(base):
    """Use the project generator for account records, and a synthetic access log."""
    user = runpy.run_path(str(base / "bench/json/gen_api.py"))["user"]
    rng = random.Random(7)
    accounts = [user(i, rng) for i in range(35_000)]
    path = base / "accounts.json"
    path.write_text(json.dumps(accounts, ensure_ascii=False), encoding="utf-8")
    expected = "".join(row["email"] + "\n" for row in accounts
                       if row["active"] and row["score"] >= 0.9).encode()
    yield "filter", path, expected
    path = base / "access.log"
    count = 0
    with path.open("wb") as log:
        for i in range(500_000):
            code = 503 if i % 97 == 0 else (404 if i % 31 == 0 else 200)
            count += code == 503
            log.write((f"2026-12-21T12:{i // 60 % 60:02}:{i % 60:02}Z GET /api/products/{i:06} "
                       f"status={code} duration={i * 37 % 10000:04}ms client=web region=west id={i:06}\n").encode())
    yield "count", path, f"{count}\n".encode()


def tools(base, jq, rg, writer):
    programs = {
        "filter": {"iron": [base / "work/filter"],
                   "simdjson_od": [base / "work/filter_simdjson"],
                   "jq": [jq, "-r", FILTER]},
        "count": {"iron": [base / "work/count", NEEDLE],
                  "memchr": [base / "work/count_memchr", NEEDLE],
                  "ripgrep": [rg, "--no-config", "--count-matches", "-F", NEEDLE]},
    }
    for task, path, expected in fixtures(base):
        samples = {name: [] for name in programs[task]}
        pairs = list(programs[task].items())
        # Six warmups and 30 recorded invocations per program. Every program
        # appears equally often at the beginning, middle and end of a round.
        for i in range(36):
            for name, command in pairs:
                start = time.perf_counter_ns()
                output = subprocess.check_output([*command, path])
                elapsed = time.perf_counter_ns() - start
                if output != expected:
                    raise ValueError(f"{task}: {name} returned unexpected output")
                if i >= 6:
                    samples[name].append(elapsed)
            pairs.append(pairs.pop(0))
        print(task, path.stat().st_size, "bytes, expected output:", len(expected), "bytes",
              expected[:28], flush=True)
        report(writer, task, path, samples)


def libraries(base, writer):
    # Rotate the first implementation on every round. Each appears
    # once in each position, always with fresh per-process warmup.
    for corpus in CORPORA:
        path = base / "data" / (corpus + ".json")
        for task in ("traverse", "parse", "serialize"):
            # On-Demand parses lazily. Compare it only when all values are consumed.
            libs = LIBRARIES + ("simdjson_od",) if task == "traverse" else LIBRARIES
            per_round = 100 // len(libs)
            samples = {name: [] for name in libs}
            checks = set()
            for i in range(len(libs)):
                for name in libs[i:] + libs[:i]:
                    command = ([base / "work/bench_iron"] if name == "iron" else
                               [base / "work/bench_ref", name])
                    result, check = subprocess.check_output(
                        [*command, task, path, "5", str(per_round)], text=True).splitlines()
                    kind, reported, mode, file, size, times = result.split()
                    if ((kind, reported, mode, file, int(size)) !=
                            ("RESULT", name, task, path.name, path.stat().st_size)):
                        raise ValueError(result)
                    ns = [int(t) for t in times.split(",")]
                    if len(ns) != per_round or min(ns) <= 0 or not check.startswith("CHECK "):
                        raise ValueError(f"Bad sample for {name} {task}")
                    samples[name].extend(ns)
                    checks.add(check)
            # The other two modes consume library-specific return values.
            # The traversal visits keys and scalar values in every document.
            if task == "traverse" and len(checks) != 1:
                raise ValueError(f"Visit checksums disagree on {corpus}: {checks}")
            report(writer, task, path, samples)


def report(writer, task, path, samples):
    for name, times in samples.items():
        writer.writerow([task, path.name, path.stat().st_size, name, " ".join(map(str, times))])
    print(task, path.name, "median ms",
          {name: statistics.median(ts) / 1e6 for name, ts in samples.items()}, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dir", type=Path, help="scratch directory passed to prepare.sh")
    parser.add_argument("--jq", default="jq")
    parser.add_argument("--rg", default="rg")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    for exe in (args.jq, args.rg):
        print(subprocess.check_output([exe, "--version"], text=True).splitlines()[0])
    with args.out.open("x", newline="") as stream:
        rows = csv.writer(stream, lineterminator="\n")
        rows.writerow(["task", "fixture", "bytes", "implementation", "samples_ns"])
        tools(args.dir.resolve(), args.jq, args.rg, rows)
        libraries(args.dir.resolve(), rows)
