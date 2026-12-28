#!/usr/bin/env python3
"""Prints the benchmark data of the website, taken from the receipts.

usage: export.py [RECEIPTS]        (default: the receipts of this repository)

A run is one workload on one machine: Iron and the implementations it is
compared with, from one receipt. For each suite and machine the newest
publishable receipt is taken, or the newest of all when none is publishable.
Only Iron and its references are read. The site's build calls this, so the page
holds no number that is not in a receipt.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
RECEIPTS = os.path.join(HERE, "..", "blood", "results")
SHOWN = ("iron", "reference")
PROGRAM = ("name", "language", "version", "compiler", "flags", "allocator", "cpu_target", "stripped_bytes")
RESULT = ("tier", "hot_path", "coded_bytes", "wall_ns_median", "wall_ns_ci95", "peak_rss_bytes_median")


def chosen(folder):
    best = {}
    for directory, _, names in os.walk(folder):
        for name in names:
            with open(os.path.join(directory, name)) as f:
                receipt = json.load(f)
            m = receipt["machine"]
            key = receipt["suite"], m["cpu"], m["system"], m["architecture"]
            rank = receipt["measurement_tier"] == "publishable", receipt["captured_at"]
            if key not in best or rank > best[key][0]:
                best[key] = rank, receipt
    return [best[key][1] for key in sorted(best)]


def runs(receipt):
    programs = receipt["programs"]
    m = receipt["machine"]
    for work in receipt["workloads"]:
        shown = [p for p in work["results"] if programs[p]["role"] in SHOWN]
        ratios = {c["against"]: {k: c[k] for k in ("ratio", "ci95", "verdict", "same_tier")}
                  for c in work["comparisons"] if programs[c["of"]]["role"] == "iron"}
        yield {
            "id": f"{work['id']}.{m['system'].lower()}-{m['architecture']}", "suite": receipt["suite"], "suite_title": receipt["title"],
            "workload": work["id"], "title": work["title"], "machine": m, "iron_version": receipt["iron_version"],
            "captured_at": receipt["captured_at"], "measurement_tier": receipt["measurement_tier"], "gates": receipt["gates"],
            "session": receipt["session"], "bytes": sum(i["bytes"] for i in work["inputs"]) * work["repeat"], "repeat": work["repeat"],
            "inputs": work["inputs"], "caveats": work["caveats"],
            "rows": [{"id": p, "iron": programs[p]["role"] == "iron", **{k: programs[p][k] for k in PROGRAM},
                      **{k: work["results"][p][k] for k in RESULT}, "samples_ns": work["results"][p]["samples"]["wall_ns"],
                      "iron_against_it": ratios.get(p)} for p in shown],
        }


def main():
    folder = sys.argv[1] if len(sys.argv) > 1 else RECEIPTS
    found = [run for receipt in chosen(folder) for run in runs(receipt)]
    if not found:
        sys.exit(f"export.py: no receipt in {folder}")
    json.dump({"schema": "iron-site.benchmarks.v1", "runs": found}, sys.stdout, indent=1)


if __name__ == "__main__":
    main()
