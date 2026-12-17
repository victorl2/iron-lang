#!/usr/bin/env python3
"""The standard library under the borrow checker (#968).

The library is never enforced in a user's build, so this gate is the only
place it is held to the rules. It fails when

  - a function of the library is stamped unverified;
  - the number of verified functions of a module falls below the baseline;
  - a function is vouched (`//iron:noborrow`) that the baseline does not
    list, or a listed one is no longer vouched;
  - a `//iron:noborrow` in the library has no comment above it saying why;
  - a function of the library has a summary with `globals(r)`, `globals(w)`
    or `globals(rw)` without names: the library knows its globals, and B7
    follows only named ones (`globals(r: g h)`);
  - a module under src/stdlib is neither reported by a fixture of
    tests/integration/borrow_stdlib nor listed as excluded with a reason.

Foreign counts (functions with no Iron body) are recorded, not gated.

Usage:
    borrow_stdlib_gate.py IRONC TESTS_DIR STDLIB_DIR            check
    borrow_stdlib_gate.py IRONC TESTS_DIR STDLIB_DIR --update   rewrite the baseline

After a deliberate change (a new module, a new vouched helper, functions
moved between modules) run it with --update and commit
tests/integration/borrow_stdlib/baseline.txt in the same change. `exclude`
lines are kept as written; a new exclusion is added by hand, with its reason.
"""
import json
import os
import re
import subprocess
import sys

# What every program below is checked with. A rule that must hold for the
# library under another setting (strict, once it exists) is added here.
CHECK_FLAGS = ["--report-borrow=json"]

STAMPS = ("verified", "vouched", "unverified", "foreign")

UNNAMED_GLOBALS = re.compile(r"globals\((r|w|rw)\)")


def report(ironc, path):
    # Every function of the library, the generated ml operators a fixture
    # does not name included (`ironc check` leaves those out, #1250).
    # and every body of the library, those no fixture reaches included
    # (--report-borrow analyzes them anyway; #1288).
    env = dict(os.environ, IRON_ML_NO_PRUNE="1", IRON_STDLIB_WHOLE="1")
    proc = subprocess.run([ironc, "check", path] + CHECK_FLAGS,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    if proc.returncode != 0:
        sys.exit(f"FAIL: check failed: {path}\n{proc.stderr}")
    try:
        return json.loads(proc.stdout)["functions"]
    except (ValueError, KeyError):
        sys.exit(f"FAIL: no report for: {path}")


def modules_on_disk(stdlib):
    found = []
    for root, _dirs, files in os.walk(stdlib):
        for name in files:
            if name.endswith(".iron"):
                found.append(os.path.relpath(os.path.join(root, name), stdlib))
    return sorted(found)


def measure(ironc, tests, stdlib):
    """Per module: the count of each stamp. And the vouched functions."""
    stamps, vouched, unnamed = {}, set(), set()
    marker = os.sep + "stdlib" + os.sep

    def add(module, functions):
        # A module imported by two fixtures is reported twice. Its plain
        # functions are the same in both; a generic one (the functions
        # behind the methods of Result) is reported once per instance a
        # fixture, or a module it imports, makes. So a function counts
        # once, by its name and line, whichever fixture reports it.
        seen = stamps.setdefault(module, {})
        for fn in functions:
            seen.setdefault((fn["name"], fn.get("line")), fn["stamp"])
            if UNNAMED_GLOBALS.search(fn.get("summary") or ""):
                unnamed.add((module, fn["name"], fn["summary"]))
            if fn["stamp"] == "vouched":
                vouched.add((module, fn["name"]))

    fixtures = os.path.join(tests, "integration", "borrow_stdlib")
    for name in sorted(os.listdir(fixtures)):
        if not name.endswith(".iron"):
            continue
        by_module = {}
        for fn in report(ironc, os.path.join(fixtures, name)):
            if fn["group"] != "stdlib":
                continue
            module = fn["file"].split(marker)[-1]
            by_module.setdefault(module, []).append(fn)
        for module, functions in by_module.items():
            add(module, functions)

    # The kernels are programs of their own, compiled into the runtime
    # ahead of time: nothing imports them, so each is checked directly.
    for module in modules_on_disk(stdlib):
        if os.path.dirname(module) != "kernels":
            continue
        path = os.path.join(stdlib, module)
        own = [fn for fn in report(ironc, path)
               if os.path.abspath(fn["file"]) == os.path.abspath(path)]
        if own:
            add(module, own)
    counts = {}
    for module, seen in stamps.items():
        counts[module] = dict.fromkeys(STAMPS, 0)
        for stamp in seen.values():
            counts[module][stamp] += 1
    return counts, vouched, unnamed


def read_baseline(path):
    modules, excluded, vouched = {}, {}, set()
    if not os.path.exists(path):
        return modules, excluded, vouched
    with open(path) as handle:
        for line in handle:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            kind, _, rest = line.partition(" ")
            rest = rest.strip()
            if kind == "module":
                fields = rest.split()
                modules[fields[0]] = {k: int(v) for k, v in (f.split("=") for f in fields[1:])}
            elif kind == "exclude":
                name, _, reason = rest.partition("|")
                excluded[name.strip()] = reason.strip()
            elif kind == "vouched":
                module, _, name = rest.partition(" ")
                vouched.add((module, name.strip()))
            else:
                sys.exit(f"FAIL: {path}: unknown line: {line}")
    return modules, excluded, vouched


def write_baseline(path, counts, excluded, vouched):
    with open(path, "w") as out:
        out.write("# Stamps of the standard library, per module (#968). Written by\n"
                  "#   tests/integration/borrow_stdlib_gate.py IRONC tests src/stdlib --update\n"
                  "# and checked by the ctest test_borrow_stdlib_gate. `exclude` lines are\n"
                  "# written by hand: a module no fixture reports, and why.\n")
        for module in sorted(counts):
            c = counts[module]
            out.write(f"module {module} verified={c['verified']} vouched={c['vouched']} "
                      f"foreign={c['foreign']}\n")
        for module, name in sorted(vouched):
            out.write(f"vouched {module} {name}\n")
        for module in sorted(excluded):
            out.write(f"exclude {module} | {excluded[module]}\n")


def unexplained_vouches(stdlib):
    """`//iron:noborrow` lines with no comment directly above."""
    bad = []
    for module in modules_on_disk(stdlib):
        with open(os.path.join(stdlib, module)) as handle:
            lines = handle.read().split("\n")
        for i, line in enumerate(lines):
            if line.strip() != "//iron:noborrow":
                continue
            above = lines[i - 1].strip() if i > 0 else ""
            if not above.startswith(("//", "--")) or above.startswith("//iron:"):
                bad.append(f"{module}:{i + 1}")
    return bad


def main():
    args = [a for a in sys.argv[1:] if a != "--update"]
    update = "--update" in sys.argv[1:]
    if len(args) != 3:
        sys.exit(__doc__)
    ironc, tests, stdlib = args
    baseline_path = os.path.join(tests, "integration", "borrow_stdlib", "baseline.txt")
    base_modules, excluded, base_vouched = read_baseline(baseline_path)
    counts, vouched, unnamed = measure(ironc, tests, stdlib)

    if update:
        write_baseline(baseline_path, counts, excluded, vouched)
        print(f"wrote {baseline_path}")
        return

    errors = []
    for module in modules_on_disk(stdlib):
        if module in counts and module in excluded:
            errors.append(f"{module} is reported by a fixture: remove its `exclude` line")
        elif module not in counts and module not in excluded:
            errors.append(f"{module} is not covered: import it from a fixture in "
                          "tests/integration/borrow_stdlib, or add an `exclude` line with the reason")
    for module in excluded:
        if not os.path.exists(os.path.join(stdlib, module)):
            errors.append(f"excluded module {module} does not exist")
        elif not excluded[module]:
            errors.append(f"excluded module {module} has no reason")

    for module, name, summary in sorted(unnamed):
        errors.append(f"{module}: {name} has the summary `{summary}`: name the globals, "
                      "`globals(r: g h)`")

    totals = dict.fromkeys(STAMPS, 0)
    for module in sorted(counts):
        c = counts[module]
        for stamp in STAMPS:
            totals[stamp] += c[stamp]
        if c["unverified"]:
            errors.append(f"{module}: {c['unverified']} unverified function(s); "
                          "see `ironc check --report-borrow=json`")
        base = base_modules.get(module)
        if base is None:
            errors.append(f"{module} is not in the baseline (run with --update)")
        elif c["verified"] < base["verified"]:
            errors.append(f"{module}: verified fell from {base['verified']} to {c['verified']}")
    for module in base_modules:
        if module not in counts:
            errors.append(f"{module} is in the baseline but no longer reported (run with --update)")

    for module, name in sorted(vouched - base_vouched):
        errors.append(f"{module}: {name} is vouched but not in the baseline: make it pass, or "
                      "justify it in a comment and run with --update")
    for module, name in sorted(base_vouched - vouched):
        errors.append(f"{module}: {name} is no longer vouched (run with --update)")
    for where in unexplained_vouches(stdlib):
        errors.append(f"{where}: `//iron:noborrow` needs a comment on the line above saying why")

    print(f"standard library: {totals['verified']} verified, {totals['vouched']} vouched, "
          f"{totals['unverified']} unverified, {totals['foreign']} foreign "
          f"in {len(counts)} modules ({len(excluded)} excluded)")
    if errors:
        for e in errors:
            print(f"FAIL: {e}")
        sys.exit(1)
    print("borrow_stdlib_gate OK")


if __name__ == "__main__":
    main()
