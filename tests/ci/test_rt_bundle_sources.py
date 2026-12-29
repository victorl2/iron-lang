#!/usr/bin/env python3
"""Every source file the runtime bundle scripts name exists (#3710).

The scripts (scripts/rt/build_*_bundle.sh) run only in the Release workflow,
so a wrong name in their lists is otherwise found when a release is built.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
scripts = sorted((ROOT / "scripts/rt").glob("build_*_bundle.sh"))
bad, seen = [], 0
for script in scripts:
    for number, line in enumerate(script.read_text(encoding="utf-8").splitlines(), 1):
        code = line.split("#", 1)[0]
        for name in re.findall(r"(?<![\w$/}])src/[\w./-]+\.[cS][^\s|]*", code):
            name = name.rstrip(");\"'")
            seen += 1
            if not (ROOT / name).is_file():
                bad.append(f"{script.relative_to(ROOT)}:{number}: no file {name}")
if len(scripts) < 3 or seen < 60:
    bad.append(f"only {seen} source names found in {len(scripts)} scripts: has their form changed?")
print("\n".join(bad))
if bad:
    sys.exit(1)
print(f"rt bundle sources OK ({seen} names in {len(scripts)} scripts)")
