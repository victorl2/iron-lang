#!/usr/bin/env python3
"""Fixes labelled keeps-behaviour keep the program's behaviour (#1163).

For every trap under tests/compile_fail/borrow, `ironc check --format=json`
lists each error's fixes with a `behaviour` label. The labels are counted.
Each keeps-behaviour fix of a trap that builds is checked by running the
program before and after the fix, with the borrow check off (the
`//iron:borrow` lines blanked): the output must be the same. The program
before the fix may stop at the run-time check the error is about, and the
fixed one runs past it, so when the first run stopped its output only has
to be the start of the second's.

A program that reads freed memory before its fix has no output to compare:
what it prints is whatever the freed block holds, which is the old bytes
on one system and other bytes on another (the macOS job, #2452). Such a
trap is a known hole of the default build and is listed in FREED_READ with
its issue: the fixed program must still build and run to the same exit
status, and its output is not compared. Where valgrind is installed every
program is also run under it before its fix, so that a trap that reads
freed memory and is not listed, and a listed trap that no longer does,
both fail.

Usage: borrow_fix_behaviour.py IRONC TESTS_DIR
Prints the counts and `borrow_fix_behaviour OK`.
"""
import collections
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LABELS = ("keeps-behaviour", "changes-effect-order", "vouch")
DIRECTIVE = re.compile(r"^[ \t]*//iron:(borrow|strict)[ \t]*$", re.M)
# How long one program may run. The programs take milliseconds; the limit
# ends a hang and is far above what a busy machine needs (#1825).
RUN_SECONDS = 300
# Traps whose program reads freed memory in a default build before the fix,
# with the issue that holds the hole. Take a trap out when its issue closes.
FREED_READ = {
}
# Traps whose program reads no freed memory, but bytes of another value: the
# elements changed places under the view, and the text of the one that came is
# what is printed. That is the defect the error is about, so the fixed program
# prints the other text. The same as above: its output is not compared.
OTHER_VALUE = {
    "view_reordered_by_drop.iron": "#3081",
    "view_reordered_lent.iron": "#3081",
    "view_reordered_lent_later.iron": "#3081",
}
VALGRIND = shutil.which("valgrind")


def check(ironc, path, cwd):
    p = subprocess.run([ironc, "check", "--format=json", path], cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
    return json.loads(p.stdout.decode())


def apply(text, edits):
    data = text.encode()
    starts = [0]
    for i, b in enumerate(data):
        if b == 10:
            starts.append(i + 1)
    starts.append(len(data))

    def off(line, col):
        return starts[line - 1] + col - 1
    for e in sorted(edits, key=lambda e: (e["line"], e["col"]), reverse=True):
        a, b = off(e["line"], e["col"]), off(e["end_line"], e["end_col"])
        data = data[:a] + e["new_text"].encode() + data[b:]
    return data.decode()


def run(ironc, text, work, name, memcheck=False):
    """Build and run `text` with the borrow check off: (built, exit, output),
    and with `memcheck`, where valgrind is installed, a fourth value: whether
    the run read freed memory (None when that was not looked at)."""
    d = tempfile.mkdtemp(dir=work)
    src = os.path.join(d, name)
    open(src, "w").write(DIRECTIVE.sub("", text))
    b = subprocess.run([ironc, "build", "--no-borrow-check", name, "-o", "prog"], cwd=d,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
    if b.returncode != 0:
        return (False, None, b.stdout.decode(errors="replace")) + ((None,) if memcheck else ())
    try:
        p = subprocess.run([os.path.join(d, "prog")], cwd=d, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=RUN_SECONDS)
        res = (True, p.returncode, p.stdout.decode(errors="replace"))
        if memcheck:
            freed = None
            if VALGRIND:
                v = subprocess.run([VALGRIND, "-q", os.path.join(d, "prog")], cwd=d,
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.PIPE, timeout=RUN_SECONDS)
                err = v.stderr.decode(errors="replace")
                freed = "Invalid read" in err or "Invalid write" in err or \
                    "Invalid free" in err
            res += (freed,)
        return res
    except subprocess.TimeoutExpired:
        return (True, "timeout", "") + ((None,) if memcheck else ())
    finally:
        shutil.rmtree(d, ignore_errors=True)


def one(args):
    ironc, traps_dir, work, name = args
    report = check(ironc, name, traps_dir)
    text = open(os.path.join(traps_dir, name)).read()
    labels = collections.Counter()
    compared = skipped = stopped = 0
    failures = []
    before = None
    for d in report["diagnostics"]:
        for fix in d.get("fixes", []):
            label = fix.get("behaviour")
            labels[label] += 1
            if label not in LABELS:
                failures.append("%s: %s has no label (%r)" % (name, fix["title"], label))
                continue
            if label == "changes-effect-order" and not fix.get("order"):
                failures.append("%s: %s changes the order but says nothing" % (name, fix["title"]))
            if label != "keeps-behaviour":
                continue
            if before is None:
                before = run(ironc, text, work, name, memcheck=True)
                freed = before[3]
                if freed and name not in FREED_READ:
                    failures.append("%s: the program reads freed memory before its fix and is "
                                    "not in FREED_READ: file the hole and list the trap" % name)
                elif freed is False and name in FREED_READ:
                    failures.append("%s: the program no longer reads freed memory before its "
                                    "fix (%s): take it out of FREED_READ" %
                                    (name, FREED_READ[name]))
            built, code, out = before[:3]
            if not built:
                skipped += 1
                continue
            built2, code2, out2 = run(ironc, apply(text, fix["edits"]), work, name)
            if not built2:
                failures.append("%s: %s: the fixed program does not build:\n%s" %
                                (name, fix["title"], out2))
                continue
            compared += 1
            if code != 0:
                stopped += 1
            if name in FREED_READ or name in OTHER_VALUE:
                # nothing to compare the output with; the exit status still is
                same = code == code2
            else:
                same = out == out2 if code == 0 else out2.startswith(out)
            if code == "timeout" or code2 == "timeout" or not same or code2 != 0 and code == 0:
                failures.append("%s: %s: before (exit %s) %r, after (exit %s) %r" %
                                (name, fix["title"], code, out, code2, out2))
    return labels, compared, skipped, stopped, failures


def main():
    ironc, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    traps_dir = os.path.join(tests, "compile_fail", "borrow")
    work = tempfile.mkdtemp(prefix="iron-fix-behaviour-")
    traps = sorted(f for f in os.listdir(traps_dir) if f.endswith(".iron"))
    labels = collections.Counter()
    compared = skipped = stopped = 0
    failures = []
    with ThreadPoolExecutor(4) as ex:
        for l, c, s, st, f in ex.map(one, [(ironc, traps_dir, work, n) for n in traps]):
            labels.update(l)
            compared += c
            skipped += s
            stopped += st
            failures.extend(f)
    shutil.rmtree(work, ignore_errors=True)
    total = sum(labels.values())
    print("fixes offered: %d; " % total +
          ", ".join("%s %d" % (k, labels[k]) for k in LABELS))
    print("keeps-behaviour fixes run before and after: %d (%d stopped at the check before the "
          "fix; %d not runnable)" % (compared, stopped, skipped))
    for f in failures:
        print("FAIL: " + f)
    if failures:
        print("borrow_fix_behaviour FAILED (%d)" % len(failures))
        return 1
    print("borrow_fix_behaviour OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
