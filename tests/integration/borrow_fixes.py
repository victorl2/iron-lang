#!/usr/bin/env python3
"""The verified fixes of borrow-check errors (#1126).

For every trap under tests/compile_fail/borrow, `ironc check --format=json`
lists each error's fixes. Each fix is applied on its own, and the edited
program is checked again: the error it was offered for must be gone, and no
error may appear that the program did not have. Then the JSON of the
fixtures under tests/integration/borrow_fixes is compared with the
`.json` file beside each one (paths made relative).

Usage: borrow_fixes.py IRONC TESTS_DIR [--update]
Prints how many traps got at least one fix, and `borrow_fixes OK`; fewer
traps with a fix than FLOOR fails.
"""
import collections
import json
import os
import subprocess
import sys
import tempfile

# Traps with at least one verified fix (#1153: 82 before the candidates
# from the path's events). Fewer is a regression of the fix finders.
FLOOR = 139


def check(ironc, path, cwd):
    p = subprocess.run([ironc, "check", "--format=json", path], cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=300)
    try:
        return json.loads(p.stdout.decode())
    except ValueError:
        sys.stderr.write(p.stdout.decode() + p.stderr.decode())
        raise


def errors(report):
    return collections.Counter((d["code"], d["message"]) for d in report["diagnostics"]
                               if d["severity"] == "error")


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


def main():
    ironc, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    update = "--update" in sys.argv
    traps_dir = os.path.join(tests, "compile_fail", "borrow")
    work = tempfile.mkdtemp(prefix="iron-borrow-fixes-")
    traps = sorted(f for f in os.listdir(traps_dir) if f.endswith(".iron"))
    with_fix = offered = 0
    by_code = collections.Counter()
    failures = []
    for name in traps:
        src = os.path.join(traps_dir, name)
        report = check(ironc, name, traps_dir)
        before = errors(report)
        text = open(src).read()
        got = False
        for d in report["diagnostics"]:
            for fix in d.get("fixes", []):
                offered += 1
                got = True
                fixed = os.path.join(work, name)
                open(fixed, "w").write(apply(text, fix["edits"]))
                after = errors(check(ironc, name, work))
                target = (d["code"], d["message"])
                new = after - before
                if new or after[target] >= before[target]:
                    failures.append("%s: %s (%s) leaves %s" % (name, fix["title"], d["code"],
                                                                sorted(after.elements())))
        if got:
            with_fix += 1
            by_code[next(d["code"] for d in report["diagnostics"] if d.get("fixes"))] += 1
    print("traps: %d, with a verified fix: %d (%.0f%%), fixes offered: %d" %
          (len(traps), with_fix, 100.0 * with_fix / max(1, len(traps)), offered))
    print("by code: " + ", ".join("%s %d" % kv for kv in sorted(by_code.items())))
    if with_fix < FLOOR:
        failures.append("only %d traps get a verified fix; %d did (#1153)" % (with_fix, FLOOR))
    for f in failures:
        print("FAIL: " + f)

    # The shape of the output, pinned.
    shape_dir = os.path.join(tests, "integration", "borrow_fixes")
    for name in sorted(f for f in os.listdir(shape_dir) if f.endswith(".iron")):
        report = check(ironc, name, shape_dir)
        got = json.dumps(report, indent=1, sort_keys=True) + "\n"
        want_path = os.path.join(shape_dir, name[:-5] + ".json")
        if update:
            open(want_path, "w").write(got)
            continue
        want = open(want_path).read() if os.path.exists(want_path) else ""
        if got != want:
            failures.append("%s: the JSON differs from %s" % (name, os.path.basename(want_path)))
            sys.stdout.write(got)
    if failures:
        print("borrow_fixes FAILED (%d)" % len(failures))
        return 1
    print("borrow_fixes OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
