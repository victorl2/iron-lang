#!/usr/bin/env python3
"""A view does not outlive the block of what it is a view of (#2710).

tests/integration/view_outlives_block holds the matrix: kinds of block
(if, else, while, for, a match arm, left by break or continue, a deferred
statement) by kinds of source (a list, a writable view, the bytes of a
String, a slice, a copy of a view, the result of a function, a field, an
element, an array of fixed size), and the bindings that are names for a
value elsewhere (the variable of a for loop, the binding of a match arm, a
val view).

  reject_*.iron   every line marked `// E0369` or `// E0370` gets exactly
                  that error and the file gets no other, in the default
                  mode, with --borrow-check=on and with strict: the rule
                  holds on every build. A line marked `// E0377 checked`
                  gets that error with the checker only (a change made
                  through a second handle, which no rule of every build
                  follows). A line with several errors names each
                  (`// E0369, E0379 checked`).
  accept_*.iron   correct programs: accepted in the three modes, built,
                  run, the output compared with the .expected beside it,
                  and run under valgrind when it is installed.

Usage: view_outlives_block.py IRONC DIR
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

MODES = [[], ["--borrow-check=on"], ["--borrow-check=strict"]]


def run(cmd, timeout=300):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def main():
    ironc, corpus = sys.argv[1], sys.argv[2]
    failures = []
    rejected = accepted = marks = 0
    for path in sorted(glob.glob(os.path.join(corpus, "reject_*.iron"))):
        rejected += 1
        want = []
        with open(path) as f:
            for number, line in enumerate(f, 1):
                m = re.search(r"// (E\d{4}(?: checked)?(?:, E\d{4}(?: checked)?)*)\s*$", line)
                for mark in m.group(1).split(", ") if m else []:
                    want.append((number, mark[:5], mark.endswith(" checked")))
        # Nothing compared is no comparison.
        if not want:
            failures.append(f"{path}: no marked line")
        marks += len(want)
        for mode in MODES:
            rc, out = run([ironc, "check", path] + mode)
            got = sorted((int(line), code) for code, line in
                         re.findall(r"^error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out, re.M))
            wanted = sorted((line, code) for line, code, checked in want if mode or not checked)
            if rc != 1 or got != wanted:
                failures.append(f"{path} {' '.join(mode) or 'default'}: exit {rc}, "
                                f"got {got}, want {wanted}")
    valgrind = shutil.which("valgrind")
    with tempfile.TemporaryDirectory() as work:
        for path in sorted(glob.glob(os.path.join(corpus, "accept_*.iron"))):
            accepted += 1
            for mode in MODES:
                rc, out = run([ironc, "check", path] + mode)
                if rc != 0:
                    failures.append(f"{path} {' '.join(mode) or 'default'}: rejected\n{out}")
            binary = os.path.join(work, os.path.basename(path)[:-5] + ".bin")
            rc, out = run([ironc, "build", path, "-o", binary])
            if rc != 0:
                failures.append(f"{path}: does not build\n{out}")
                continue
            with open(path[:-5] + ".expected") as f:
                expected = f.read()
            p = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
            if p.returncode != 0 or p.stdout.decode("utf-8", "replace") != expected:
                failures.append(f"{path}: exit {p.returncode}, output differs from .expected")
            if valgrind:
                p = subprocess.run([valgrind, "--quiet", "--error-exitcode=97", "--leak-check=full",
                                    "--errors-for-leak-kinds=definite", binary],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=900)
                err = p.stderr.decode("utf-8", "replace")
                if p.returncode != 0 or err.strip():
                    failures.append(f"{path}: valgrind (exit {p.returncode})\n{err}")
    if rejected < 3 or accepted < 2:
        failures.append(f"only {rejected} rejected and {accepted} accepted fixtures were found")
    for failure in failures:
        print("FAIL:", failure)
    if failures:
        return 1
    print(f"view_outlives_block OK: {marks} marked errors in {rejected} files, {accepted} accepted "
          f"programs{'' if valgrind else ' (no valgrind)'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
