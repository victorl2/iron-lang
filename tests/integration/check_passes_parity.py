#!/usr/bin/env python3
"""`ironc check` leaves out what only code generation, the reports and the
editor read (#3515, iron_analysis_set_diagnostics_only in
src/analyzer/analyzer.h). This test holds that to "nothing changes":

    check_passes_parity.py IRONC SRC_DIR [-j N] [--all] [--limit N]

A .iron file under tests/, examples/ and apps/ of SRC_DIR is checked with
the passes left out and with all of them (IRON_CHECK_EVERY_PASS=1). Exit
status, standard output and standard error are the same, byte for byte, the
statistics of the standard library's elision (IRON_STDLIB_TRACE) included:
the pass that was cut short also finds out whether the analysis reached a
body it had left out and has to be done again (src/analyzer/stdlib_reach.h).

Each file is checked with the borrow checker on; one in eight also with it
off and strict, as JSON, for the web, and with every standard library body
left out (IRON_STDLIB_ELIDE_ALL=1), where each program that calls into the
library has to be done again. --all runs every file in every way.
"""
import argparse
import concurrent.futures
import os
import subprocess
import tempfile

from stdlib_elide_parity import corpus

TIMEOUT = 600
WAYS = [
    (["--borrow-check=on"], {}),
    (["--borrow-check=off"], {}),
    (["--borrow-check=strict"], {}),
    (["--borrow-check=on", "--format=json"], {}),
    (["--borrow-check=on", "--target=web"], {}),
    (["--borrow-check=on"], {"IRON_STDLIB_ELIDE_ALL": "1"}),
]
OURS = ("IRON_STDLIB_WHOLE", "IRON_STDLIB_ELIDE_ALL", "IRON_STDLIB_ELIDE_REPORT",
        "IRON_CHECK_EVERY_PASS")


def run(ironc, args, path, extra, cwd):
    env = {k: v for k, v in os.environ.items() if k not in OURS}
    env.update(extra, IRON_STDLIB_TRACE="1")
    try:
        p = subprocess.run([ironc, "check"] + args + [path], cwd=cwd, env=env,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return None, b"", b"timeout"
    return p.returncode, p.stdout, p.stderr


def one(ironc, path, ways):
    problems, again = [], 0
    with tempfile.TemporaryDirectory(prefix="iron-passes-") as cwd:
        for args, extra in ways:
            every = run(ironc, args, path, dict(extra, IRON_CHECK_EVERY_PASS="1"), cwd)
            less = run(ironc, args, path, extra, cwd)
            again += b"stdlib-elide: fall-back" in less[2]
            if every == less and every[0] is not None:
                continue
            problems.append("%s %s: exit %s / %s\n--- every pass\n%s\n--- as usual\n%s" % (
                " ".join(args), extra or "", every[0], less[0],
                b"".join(every[1:])[-1500:].decode(errors="replace"),
                b"".join(less[1:])[-1500:].decode(errors="replace")))
    return problems, again


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("src")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--limit", type=int, default=0)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    files = corpus(a.src)
    if a.limit:
        files = files[:a.limit]
    fails = runs = again = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        work = {}
        for i, rel in enumerate(files):
            ways = WAYS if a.all or i % 8 == 0 else WAYS[:1]
            runs += len(ways)
            work[ex.submit(one, ironc, os.path.join(os.path.abspath(a.src), rel), ways)] = rel
        for f in concurrent.futures.as_completed(work):
            problems, n = f.result()
            again += n
            for p in problems:
                print("FAIL %s: %s" % (work[f], p))
                fails += 1
    if not again:
        print("FAIL no analysis was done again: the test shows nothing about that")
        fails += 1
    if fails:
        raise SystemExit(1)
    print("check_passes_parity OK: %d files, %d comparisons, %d analyses done again" %
          (len(files), runs, again))


if __name__ == "__main__":
    main()
