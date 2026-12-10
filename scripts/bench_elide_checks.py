#!/usr/bin/env python3
"""What dropping run-time checks would gain (#1133).

No borrow rule is eligible to drop a check yet, so a real build drops none.
This measures what the toggle would gain once rules are, on the benchmark
suite (tests/benchmarks/problems), with ironc_elide_measure, the compiler
built for measurement only:

  checked  `--release`: every run-time check.
  rules    `--release --elide-checks` with IRON_ELIDE_FORCE=rules: every
           rule taken as eligible; the function conditions still apply, so
           a function that reaches vouched, foreign or unverified code, or
           a task, keeps its checks. What the toggle gives when every rule
           is eligible.
  all      `--release --elide-checks` with IRON_ELIDE_FORCE=all: every
           check the pass knows dropped everywhere. An upper bound, not a
           build anyone can make.

Each binary runs SAMPLES times, interleaved and in a rotating order, and
the minimum and the median of the benchmark's own "Total time" are
compared. A variant whose generated C is the same as the checked build's
is the same program: it is not run again, and the summary counts only the
problems where the C differs. Output is checked against the
problem's expected_output.txt on every variant.

Usage: scripts/bench_elide_checks.py BUILD/ironc_elide_measure
           [--problems a,b] [--samples N] [--jobs N] [--markdown]
"""

import argparse
import concurrent.futures
import hashlib
import os
import re
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
PROBLEMS = REPO / "tests" / "benchmarks" / "problems"
VARIANTS = ("checked", "rules", "all")
NOTE = re.compile(r"note: --report-elided: (\d+) checks? dropped in \d+ functions?, (\d+) kept")


def build(ironc, src, out_dir, variant):
    out_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    args = [ironc, "build", "--release", "-o", str(out_dir / "main")]
    if variant != "checked":
        env["IRON_ELIDE_FORCE"] = variant
        args += ["--elide-checks", "--report-elided"]
    args.append(str(src))
    p = subprocess.run(args, cwd=out_dir, env=env, capture_output=True, text=True)
    if p.returncode != 0:
        return None, None, None, p.stderr[-400:]
    dropped = kept = None
    m = NOTE.search(p.stderr)
    if m:
        dropped, kept = int(m.group(1)), int(m.group(2))
    c_dir = out_dir / "c"
    c_dir.mkdir(exist_ok=True)
    c_args = [a for a in args if a not in ("--report-elided",)]
    c_args = c_args[:2] + ["--emit-c"] + [a for a in c_args[2:] if a not in ("-o", str(out_dir / "main"))]
    subprocess.run(c_args, cwd=c_dir, env=env, capture_output=True, text=True)
    digest = hashlib.sha256()
    for f in sorted((c_dir / ".iron-build").glob("*.c")) if (c_dir / ".iron-build").exists() else []:
        digest.update(f.read_bytes())
    return dropped, kept, digest.hexdigest(), None


def total_ms(output):
    m = re.search(r"Total time: (\d+) ns", output)
    if m:
        return int(m.group(1)) / 1e6
    m = re.search(r"Total time: (\d+(?:\.\d+)?) ms", output)
    return float(m.group(1)) if m else None


def correct(output, expected):
    if not expected.exists():
        return True
    lines = [l for l in expected.read_text().splitlines() if l.strip()]
    return all(l in output for l in lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--problems", default="")
    ap.add_argument("--samples", type=int, default=7)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--markdown", action="store_true")
    a = ap.parse_args()
    ironc = str(Path(a.ironc).resolve())
    wanted = {p for p in a.problems.split(",") if p}
    problems = sorted(d for d in PROBLEMS.iterdir()
                      if (d / "main.iron").exists() and (not wanted or d.name in wanted))

    work = Path(tempfile.mkdtemp(prefix="iron-bench-elide-"))
    jobs = [(p, v) for p in problems for v in VARIANTS]
    built = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        futs = {ex.submit(build, ironc, p / "main.iron", work / p.name / v, v): (p, v) for p, v in jobs}
        for f in concurrent.futures.as_completed(futs):
            built[futs[f]] = f.result()

    rows = []
    for p in problems:
        if any(built[(p, v)][3] for v in VARIANTS):
            err = next(built[(p, v)][3] for v in VARIANTS if built[(p, v)][3])
            rows.append({"name": p.name, "error": "build: " + err.strip().splitlines()[-1]})
            continue
        same = {v: built[(p, v)][2] == built[(p, "checked")][2] for v in VARIANTS if v != "checked"}
        runs = ["checked"] + [v for v in VARIANTS if v != "checked" and not same[v]]
        times = {v: [] for v in VARIANTS}
        error = None
        for s in range(a.samples):
            for v in runs[s % len(runs):] + runs[:s % len(runs)]:
                try:
                    r = subprocess.run([str(work / p.name / v / "main")], capture_output=True,
                                       text=True, timeout=a.timeout, cwd=work / p.name / v)
                except subprocess.TimeoutExpired:
                    error = f"{v}: timeout"
                    break
                out = r.stdout + r.stderr
                if r.returncode != 0 or (s == 0 and not correct(out, p / "expected_output.txt")):
                    error = f"{v}: exit {r.returncode} or wrong output"
                    break
                ms = total_ms(out)
                if ms is None:
                    error = f"{v}: no Total time line"
                    break
                times[v].append(ms)
            if error:
                break
        if error:
            rows.append({"name": p.name, "error": error})
            continue
        for v in VARIANTS:
            if not times[v]:
                times[v] = times["checked"]
        med = {v: statistics.median(times[v]) for v in VARIANTS}
        low = {v: min(times[v]) for v in VARIANTS}
        rows.append({"name": p.name, "med": med, "min": low, "same": same,
                     "rules_dropped": built[(p, "rules")][0], "rules_kept": built[(p, "rules")][1],
                     "all_dropped": built[(p, "all")][0]})

    ok = [r for r in rows if "med" in r]
    def gain(r, v, k="min"):
        return (r[k]["checked"] - r[k][v]) / r[k]["checked"] * 100 if r[k]["checked"] else 0.0

    if a.markdown:
        print("| Problem | Checks dropped (rules / all) | Kept (rules) | checked ms (min) | rules ms | all ms | rules gain | all gain |")
        print("|---|---|---|---|---|---|---|---|")
    for r in rows:
        if "error" in r:
            line = f"{r['name']}: {r['error']}"
            print(("| " + r["name"] + " | " + r["error"].replace("|", "/") + " | | | | | | |") if a.markdown else line)
            continue
        m = r["min"]
        if a.markdown:
            print(f"| {r['name']} | {r['rules_dropped']} / {r['all_dropped']} | {r['rules_kept']} | "
                  f"{m['checked']:.2f} | {m['rules']:.2f} | {m['all']:.2f} | "
                  f"{gain(r, 'rules'):+.1f}% | {gain(r, 'all'):+.1f}% |")
        else:
            print(f"{r['name']:<40} dropped {r['rules_dropped']:>3}/{r['all_dropped']:<3} kept {r['rules_kept']:>3}  "
                  f"checked {m['checked']:9.2f} ms  rules {m['rules']:9.2f} ms ({gain(r, 'rules'):+5.1f}%)  "
                  f"all {m['all']:9.2f} ms ({gain(r, 'all'):+5.1f}%)")

    def geo(v, k, rs):
        ratios = [r[k][v] / r[k]["checked"] for r in rs if r[k]["checked"] >= 1.0 and r[k][v] > 0]
        return (statistics.geometric_mean(ratios) if ratios else 1.0), len(ratios)

    print()
    print(f"problems measured: {len(ok)} of {len(rows)}")
    for v in ("rules", "all"):
        diff = [r for r in ok if not r["same"][v]]
        print(f"{v}: C differs from the checked build in {len(diff)} problems")
        for k in ("min", "med"):
            g, n = geo(v, k, diff)
            print(f"  {k}: geometric mean time {g:.4f} of checked over {n} problems "
                  f"(>= 1 ms) ({(1 - g) * 100:+.2f}%)")
        g, n = geo(v, "min", ok)
        print(f"  min, every problem (same C counts as 1.0): {g:.4f} ({(1 - g) * 100:+.2f}%) over {n}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
