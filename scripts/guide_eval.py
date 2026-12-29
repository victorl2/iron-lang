#!/usr/bin/env python3
"""Compile and run the programs of one guide evaluation, once each.

The evaluation asks whether the guide cards (docs/guide/) are enough to write
Iron that compiles: tests/guide_eval/README.md has the protocol. This takes a
directory with one program per task of tests/guide_eval/tasks.toml, named
<task>.iron, builds and runs each one time, and writes what happened as a
Markdown table: how far the program got and the diagnostics it was given.
It changes no program and tries nothing twice.

Run by hand, not by CI: what it measures is the text, not the compiler.

Usage: guide_eval.py IRON DIR [--flags=--borrow-check=on] [--logs DIR]
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
import tomllib
from collections import Counter
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TASKS = REPO / "tests" / "guide_eval" / "tasks.toml"
CODE = re.compile(r"^(?:error|warning)\[([EW]\d{4})\]", re.MULTILINE)
TIMEOUT = 900


def run(command, cwd, stdin=""):
    try:
        done = subprocess.run(command, cwd=cwd, input=stdin, capture_output=True, text=True,
                              errors="replace", timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return None, "", f"no end after {TIMEOUT} s"
    return done.returncode, done.stdout, done.stderr


def attempt(iron: Path, task: dict, source: Path, flags: list[str]) -> tuple[str, str, str]:
    """(result, diagnostics, log) of one program."""
    if not source.exists():
        return "not written", "", ""
    with tempfile.TemporaryDirectory(prefix="iron-guide-eval-") as tmp:
        work = Path(tmp)
        for name, text in task.get("files", {}).items():
            (work / name).write_text(text, encoding="utf-8")
        program = work / source.name
        program.write_bytes(source.read_bytes())
        if task.get("mode") == "test":
            status, out, err = run([str(iron), "test", str(program), *flags], work)
            log = out + err
            codes = Counter(CODE.findall(log))
            built = not any(code.startswith("E") for code in codes)
            # A run without a single test is not a pass.
            result = "right" if status == 0 and " ... ok" in log else \
                     "wrong result" if built else "does not compile"
        else:
            status, out, err = run([str(iron), "build", str(program), "-o", str(work / "program"), *flags], work)
            log = out + err
            codes = Counter(CODE.findall(log))
            if status != 0:
                result = "does not compile"
            else:
                status, out, err = run([str(work / "program"), *task.get("args", [])], work, task.get("stdin", ""))
                log += f"--- status {status}, output ---\n{out}{err}"
                result = "right" if status == task.get("status", 0) and out == task["expect"] else "wrong result"
    listed = ", ".join(code if n == 1 else f"{code} x{n}" for code, n in sorted(codes.items()))
    return result, listed, log


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("iron", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--flags", default="", help="compiler flags, separated by spaces")
    parser.add_argument("--logs", type=Path, help="keep what the compiler and each program printed here")
    args = parser.parse_args()
    tasks = tomllib.loads(TASKS.read_text(encoding="utf-8"))["task"]
    totals: Counter = Counter()
    print("| Task | First attempt | Diagnostics |\n|---|---|---|")
    for task in tasks:
        name = task["name"]
        result, codes, log = attempt(args.iron.resolve(), task, args.directory / f"{name}.iron", args.flags.split())
        totals[result] += 1
        print(f"| `{name}` | {result} | {codes} |", flush=True)
        if args.logs:
            args.logs.mkdir(parents=True, exist_ok=True)
            (args.logs / f"{name}.log").write_text(log, encoding="utf-8")
    print(f"\n{totals['right']} of {len(tasks)} right, {totals['wrong result']} compiled with a wrong result, "
          f"{totals['does not compile']} did not compile, {totals['not written']} not written.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
