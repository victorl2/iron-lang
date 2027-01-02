#!/usr/bin/env python3
"""`pub` on a field changes who may name it, not what an access does (#2968).

A `pub` field is read and written in place, as any field is. A rule that
leaves such an access out, from the time it went through a getter, accepts a
race or refuses a correct program. So each fixture below is checked as it is
and again with `pub` on the fields of its objects, in the three modes: both
must be accepted, or both rejected with the same codes.

The programs of the thread generator (tests/fuzz/thread_fuzz.py), which writes
no `pub` itself, are taken the same way: the reference model holds for them as
long as `pub` changes no verdict.

A field of function type is left as it is (a call of it would name the getter),
and so is one whose type a getter cannot return (E0280).

Usage: pub_field_verdicts.py IRONC ROOT [SEEDS]
"""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

FAMILIES = {
    "tests/compile_fail/borrow/thread_*.iron": 150,
    "tests/integration/borrow_accept/thread_*.iron": 40,
    "tests/compile_fail/borrow/for_element_by_view_slice*.iron": 1,
    "tests/integration/for_view_of_list/slice_*.iron": 1,
    "tests/integration/v4/regressions/for_view_slice_*.iron": 3,
}
# How the generator is asked to write its programs, each for seeds 1 to SEEDS.
WRITINGS = ({}, {"handles": True}, {"closures": True}, {"globals_": True},
            {"objects": True}, {"values": True}, {"places": True}, {"parallel": True})
SEEDS = 8
MODES = ([], ["--borrow-check=on"], ["--borrow-check=strict"])
OBJECT = re.compile(r"(pub )?(?:threadsafe )?(nocopy )?object\b.*\{")
FIELD = r"(var|val) (?=\w+\s*:(?!.*\bfunc\b))"


def with_pub(source, skip):
    """The source with `pub` on each field, but for the lines in `skip`."""
    out, inside = [], False
    for number, line in enumerate(source.split("\n"), 1):
        opens = OBJECT.match(line)
        if number not in skip:
            if opens:
                line = re.sub(r"(?<=[{,;] )" + FIELD, r"pub \1 ", line)
            elif inside:
                line = re.sub(r"^    " + FIELD, r"    pub \1 ", line)
        if opens:
            inside = "}" not in line
        elif line.startswith("}"):
            inside = False
        out.append(line)
    return "\n".join(out)


def check(ironc, path, mode):
    run = subprocess.run([ironc, "check", *mode, path], capture_output=True, text=True,
                         errors="replace", timeout=300)
    text = run.stdout + run.stderr
    return (run.returncode, sorted(set(re.findall(r"error\[(E\d+)\]", text)))), text


def generated(work, seeds):
    """The generator's programs, written to files."""
    sys.path.insert(0, os.path.join("tests", "fuzz"))
    import thread_fuzz
    import thread_model
    paths = []
    for number, writing in enumerate(WRITINGS):
        for seed in range(1, seeds + 1):
            path = os.path.join(work, f"generated_{number}_{seed}.iron")
            with open(path, "w", encoding="utf-8") as f:
                f.write(thread_model.render(thread_fuzz.generate(seed, **writing).like(split=True))[0])
            paths.append(path)
    return paths


def compare(ironc, path, work):
    """None when no field takes `pub`, else the differences as lines."""
    with open(path, encoding="utf-8") as f:
        source = f.read()
    twin = os.path.join(work, "pub_" + path.replace(os.sep, "_"))
    skip = set()
    while True:
        changed = with_pub(source, skip)
        if changed == source:
            return None
        with open(twin, "w", encoding="utf-8") as f:
            f.write(changed)
        _, text = check(ironc, twin, [])
        refused = {int(n) for n in re.findall(r"error\[E0280\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", text)}
        if not refused - skip:
            break
        skip |= refused
    problems = []
    for mode in MODES:
        was, _ = check(ironc, path, mode)
        now, _ = check(ironc, twin, mode)
        if was != now:
            problems.append(f"{path} {' '.join(mode) or 'default'}: {was}, with `pub` {now}")
    return problems


def main():
    ironc, root = os.path.abspath(sys.argv[1]), sys.argv[2]
    seeds = int(sys.argv[3]) if len(sys.argv) > 3 else SEEDS
    os.chdir(root)
    failed, compared = [], 0
    with tempfile.TemporaryDirectory() as work, \
            concurrent.futures.ThreadPoolExecutor(2) as pool:
        families = [(p, least, sorted(glob.glob(p))) for p, least in FAMILIES.items()]
        families.append(("the generator", seeds * len(WRITINGS), generated(work, seeds)))
        for pattern, least, paths in families:
            results = [r for r in pool.map(lambda p: compare(ironc, p, work), paths)
                       if r is not None]
            if len(results) < least:
                failed.append(f"{pattern}: only {len(results)} programs with a field, expected {least}")
            compared += len(results)
            failed += [line for r in results for line in r]
    for line in failed:
        print("FAIL:", line)
    if failed:
        return 1
    print(f"pub_field_verdicts OK ({compared} programs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
