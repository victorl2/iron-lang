#!/usr/bin/env python3
"""What a build of a large program compiles again (#3513).

A project of ten vendored libraries with 2,200 functions is over the size at
which a default build cuts the generated C into units. An edit inside one
function compiles one unit; a release build, a debug build and a small
program are one file; and the build key of the test runners tells a cut
program from the same program in one file.

  edit_one_unit.py IRON IRONC
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

iron, ironc = (str(Path(p).resolve()) for p in sys.argv[1:3])
work = Path(tempfile.mkdtemp(prefix="iron-units-"))
project = work / "p"
env = dict(os.environ, IRON_CACHE_DIR=str(work / "cache"))
for name in ("IRON_C_UNITS", "IRON_NO_C_CACHE", "IRON_NO_CACHE", "IRON_BUILD_KEY_FILE", "IRON_BUILD_KEY_DIR"):
    env.pop(name, None)
LIBS, FUNCS = 10, 220


def write_library(k):
    d = project / "vendor" / f"lib{k}"
    (d / "src").mkdir(parents=True)
    (d / "iron.toml").write_text(f'[package]\nname = "lib{k}"\nversion = "0.1.0"\ntype = "lib"\n')
    text = [f"pub var lib{k}_calls: Int = 0\n"]
    for i in range(FUNCS):
        inner = f"lib{k}_f{i - 1}(x + {i})" if i else (f"lib{k - 1}_f{FUNCS - 1}(x)" if k else "x")
        text.append(f"pub func lib{k}_f{i}(x: Int) -> Int {{\n    lib{k}_calls = lib{k}_calls + 1\n"
                    f"    if x % 7 == {i % 7} {{ return x + {i} }}\n    return {inner} * 3 % 1000003\n}}\n")
    text.append(f'pub func lib{k}_name() -> String {{ return "library number {k}, a long literal" }}\n')
    (d / "src" / "lib.iron").write_text("".join(text))


def check(what, ok, detail=""):
    if not ok:
        print(f"FAIL: {what}\n{detail[-3000:]}")
        sys.exit(1)
    print(f"ok: {what}")


def build(*args, tool=None, cwd=None, extra=None):
    r = subprocess.run(tool or [iron, "build", "--verbose", *args], cwd=cwd or project, capture_output=True,
                       text=True, errors="replace", env=dict(env, **(extra or {})), timeout=1200)
    check("the build works", r.returncode == 0, r.stdout + r.stderr)
    units = re.search(r"note: the program is cut into (\d+) units", r.stderr)
    compiled = re.search(r"note: C object cache: \d+ reused, (\d+) compiled", r.stderr)
    return int(units.group(1)) if units else 0, int(compiled.group(1)) if compiled else None


def output():
    return subprocess.run([str(project / "target" / "app")], capture_output=True, text=True, timeout=120).stdout


try:
    (project / "src").mkdir(parents=True)
    (project / "iron.toml").write_text('[package]\nname = "app"\nversion = "0.1.0"\ntype = "bin"\n')
    for k in range(LIBS):
        write_library(k)
    calls = " + ".join(f"lib{k}_calls" for k in range(LIBS))
    (project / "src" / "main.iron").write_text(
        f'func main() {{\n    println("{{lib9_f{FUNCS - 1}(12345)}} {{{calls}}} {{lib3_name()}}")\n}}\n')

    units, _ = build(extra={"IRON_C_UNITS": "off"})
    check("IRON_C_UNITS=off is one file", units == 0)
    whole = output()
    units, _ = build()
    check(f"a program of {LIBS * FUNCS} functions is cut", units > 2, str(units))
    check("it prints the same", output() == whole and "library number 3" in whole, output())
    source = project / "vendor" / "lib4" / "src" / "lib.iron"
    text = source.read_text()
    for name, old, new in (("a number", "return x + 100 ", "return x + 101 "),
                           ("a line more", "pub func lib4_f100(x: Int) -> Int {\n",
                            "pub func lib4_f100(x: Int) -> Int {\n    val more = \"a literal that is new here\"\n"
                            "    if x == -5 { println(more) }\n")):
        check("the text to edit is there", old in text)
        source.write_text(text.replace(old, new))
        _, compiled = build()
        check(f"an edit of one function ({name}) compiles one unit", compiled == 1, str(compiled))
        source.write_text(text)
    _, compiled = build()
    check("the first text compiles nothing", compiled == 0 and output() == whole, str(compiled))
    units, _ = build("--dev")
    check("--dev is cut", units > 2 and output() == whole)
    units, _ = build("--release")
    check("--release is one file", units == 0 and output() == whole)

    small = work / "small.iron"
    small.write_text('var g: Int = 1\nfunc f(x: Int) -> Int { g = g + x\n return g }\n'
                     'func main() { println("{f(2)}") }\n')
    keys = {}
    for mode in ("off", "force", "auto", "force"):
        key = work / "key"
        units, _ = build(tool=[ironc, "build", str(small), "-o", str(work / "small"), "--verbose"], cwd=work,
                         extra={"IRON_C_UNITS": mode, "IRON_BUILD_KEY_FILE": str(key),
                                "IRON_BUILD_KEY_DIR": str(work / "keys")})
        check(f"IRON_C_UNITS={mode}: {units} units", (units > 0) == (mode == "force"))
        keys.setdefault(mode, set()).add(key.read_text())
    check("a cut build has a build key of its own",
          len(keys["force"]) == 1 and keys["off"] == keys["auto"] and keys["off"] != keys["force"], str(keys))
    print("edit_one_unit OK")
finally:
    shutil.rmtree(work, ignore_errors=True)
