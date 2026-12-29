#!/usr/bin/env python3
"""The runtime bundle scripts can compile what they name (#3710).

The scripts (scripts/rt/build_*_bundle.sh) run only in the Release workflow,
so what they cannot compile is otherwise found when a release is built. Every
source file they name exists, and no file of the runtime or the library
includes a header of the Linux kernel: the Linux bundles are compiled against
musl, which has none.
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
for folder in ("src/util", "src/runtime", "src/stdlib"):
    for path in sorted((ROOT / folder).glob("*.[ch]")):
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            if re.match(r"\s*#\s*include\s*<(linux|asm|asm-generic)/", line):
                bad.append(f"{path.relative_to(ROOT)}:{number}: a kernel header, which musl does not have: {line.strip()}")
print("\n".join(bad))
if bad:
    sys.exit(1)
print(f"rt bundle sources OK ({seen} names in {len(scripts)} scripts)")
