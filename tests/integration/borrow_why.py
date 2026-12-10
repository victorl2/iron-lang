#!/usr/bin/env python3
"""`iron check --why` and `--why-summary` (#1129).

Every fixture in tests/integration/borrow_why marks the lines to ask about
with a trailing `-- why` comment (`-- why:13,23` asks at those columns,
one answer each), and the functions whose summary to
explain with `-- why-summary: <func>` lines. The JSON answers of a fixture,
in order, are compared with its sibling .json (`--update` rewrites them).

Usage: borrow_why.py <ironc> <tests dir> [--update]
"""
import json
import os
import re
import subprocess
import sys
import time


def ask(ironc, cwd, name, flag):
    start = time.monotonic()
    p = subprocess.run([ironc, "check", flag, "--format=json", name], cwd=cwd,
                       capture_output=True, text=True, timeout=120)
    took = time.monotonic() - start
    try:
        return json.loads(p.stdout), took
    except json.JSONDecodeError:
        sys.exit(f"FAIL: {name} {flag}: not JSON (exit {p.returncode}):\n{p.stdout}\n{p.stderr}")


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    ironc, tests = os.path.abspath(sys.argv[1]), sys.argv[2]
    update = "--update" in sys.argv[3:]
    root = os.path.join(tests, "integration", "borrow_why")
    failed, slowest = 0, 0.0
    for name in sorted(os.listdir(root)):
        if not name.endswith(".iron"):
            continue
        answers = []
        with open(os.path.join(root, name)) as f:
            for n, line in enumerate(f, 1):
                m = re.match(r"\s*-- why-summary: (\S+)", line)
                w = re.search(r"\S.*-- why(?::([\d,]+))?\s*$", line)
                if m:
                    flags = [f"--why-summary={m.group(1)}"]
                elif w and w.group(1):
                    flags = [f"--why={name}:{n}:{c}" for c in w.group(1).split(",")]
                elif w:
                    flags = [f"--why={name}:{n}"]
                else:
                    continue
                for flag in flags:
                    out, took = ask(ironc, root, name, flag)
                    slowest = max(slowest, took)
                    answers.append(out)
        want_path = os.path.join(root, name[:-5] + ".json")
        got = json.dumps(answers, indent=1, sort_keys=True) + "\n"
        if update:
            with open(want_path, "w") as f:
                f.write(got)
            continue
        with open(want_path) as f:
            want = f.read()
        if got != want:
            failed += 1
            print(f"FAIL: {name}: the answers differ from {os.path.basename(want_path)}")
            print(got)
    print(f"slowest answer: {slowest * 1000:.0f} ms")
    if failed:
        sys.exit(1)
    print("borrow_why OK")


if __name__ == "__main__":
    main()
