#!/usr/bin/env python3
"""The pointer and thread rules read the initializer of a global (#2340, #2685).

usage: global_initializer_pointers.py <ironc> <tests directory>

1. Every program of tests/compile_fail/borrow that is E0375, E0376, E0378 or
   E0379, with the body of its `main` moved into a lambda: once into the lambda a
   global is declared with, once into one that `main` gives to a function
   which hands it back. The first must be rejected where the second is, in
   the mode `on`. What a lambda or a task of that body captures is known there
   as in a function (#2685).
2. The programs below, where the initializer is an expression: a stale one
   stops when it is built with the checker off and is rejected with the code
   beside it in `on` and `strict`, a good one is accepted and runs.
"""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

MAIN = re.compile(r"^func main\(\)\s*(?:->\s*Void\s*)?\{", re.M)
END = re.compile(r"^\}", re.M)
CODES = {"E0375", "E0376", "E0378", "E0379"}

SHAPES = """object Cell {
    val v: Int
    val marks: [Int]
}
interface Shape {
    func cell() -> *Cell
}
object Circle impl Shape {
    val c: Cell
    func cell() -> *Cell { return self.c }
}
object Square impl Shape {
    val pad: Int
    val k: Cell
    func cell() -> *Cell { return self.k }
}
func mk(n: Int) -> Shape {
    if n % 2 == 0 { return Circle(Cell(n, [n, n])) }
    return Square(4096, Cell(n, [n]))
}
func bump(var s: Shape, n: Int) -> Int {
    s = mk(n)
    return n
}
func look(var s: Shape) -> Int { return s.cell().v }
func pick(c: *Cell, n: Int) -> Int { return c.v + n }
object Kept {
    val p: *Cell
    val n: Int
}
func kept(c: *Cell, n: Int) -> Kept { return Kept(c, n) }
func run(f: func() -> Int) -> Int { return f() }
object Holder {
    var note: String
    init(i: Int) { self.note = "note number {i} long enough for the heap" }
}
func first(p: *Holder) -> *Holder { return p }
var G: Shape = mk(2)
var F: Shape = mk(4)
"""
LIST = """var xs: [Holder] = [Holder(1), Holder(2)]
func grow() { for i in range(40) { xs.push(Holder(i)) } }
"""

COUNT = """func count(items: [Int], f: func(Int) -> Bool) -> Int {
    var n = 0
    for x in items { if f(x) { n += 1 } }
    return n
}
func big(n: Int) -> Bool { return n > 5 }
"""
EACH = """func each(f: func(*Holder) -> Void) {
    for h in xs {
        f(h)
        println(h.note.upper())
    }
}
"""

# name: (the code, or None for a good program; the globals; the body of `main`)
PROGRAMS = {
    "a later operand": ("E0376", "val X: Int = pick(G.cell(), bump(G, 3))", "println(\"{X}\")"),
    "a later operand, var": ("E0376", "var X: Int = pick(G.cell(), bump(G, 3))", "println(\"{X}\")"),
    "a later operand, in a binary": ("E0376", "val X: Int = 1 + pick(G.cell(), bump(G, 3))", "println(\"{X}\")"),
    "kept in an object": ("E0376", "val X: Kept = kept(G.cell(), bump(G, 3))", "println(\"{X.p.v}\")"),
    "constructed": ("E0376", "val X: Kept = Kept(G.cell(), bump(G, 3))", "println(\"{X.p.v}\")"),
    "in a lambda": ("E0376", "val f: func() -> Int = func() -> Int {\n    val p = G.cell()\n    G = mk(3)\n    return p.v\n}", "println(\"{f()}\")"),
    "in a lambda that is given": ("E0376", "val X: Int = run(func() -> Int {\n    var s: Shape = mk(2)\n    val p = s.cell()\n    s = mk(3)\n    return p.v\n})", "println(\"{X}\")"),
    "a local that ended": ("E0376", "val f: func() -> Int = func() -> Int {\n    var q: ?*Cell = null\n    {\n        val c = Cell(5, [1])\n        q = c\n    }\n    if q != null { return q.v }\n    return 0\n}", "println(\"{f()}\")"),
    "freed": ("E0375", "val f: func() -> Int = func() -> Int {\n    val h = heap Cell(1, [2])\n    free h\n    return h.v\n}", "println(\"{f()}\")"),
    "an element kept": ("E0376", LIST + "val q: *Holder = first(xs[0])", "grow()\n    println(q.note.upper())"),
    "an element kept, var": ("E0376", LIST + "var q: *Holder = first(xs[0])", "grow()\n    println(q.note.upper())"),
    "another global assigned": (None, "val X: Int = pick(G.cell(), bump(F, 3))", "println(\"{X}\")"),
    "assigned first": (None, "val X: Int = bump(G, 3) + pick(G.cell(), 1)", "println(\"{X}\")"),
    "only read": (None, "val X: Int = pick(G.cell(), look(G))", "println(\"{X}\")"),
    "a pointer into a global": (None, "val C: Cell = Cell(1, [2])\nval P: *Cell = C", "println(\"{P.v}\")"),
    "a pointer into an interface value": (None, "val P: *Cell = G.cell()", "println(\"{P.v}\")"),
    "an element read after the call": ("E0376", LIST + "val N: Int = first(xs[0]).note.len()", "println(\"{N}\")"),
    "an element lent": (None, LIST + "func size(p: *Holder) -> Int { return p.note.len() }\nval N: Int = size(xs[0])", "grow()\n    println(\"{N}\")"),
    "a function that loops, called by its name": (None, COUNT + "val f: func() -> Int = func() -> Int { return count([1, 7], big) }", "println(\"{f()}\")"),
    "a function that loops, in a local val": (None, COUNT + "val f: func() -> Int = func() -> Int {\n    val c = count\n    return c([1, 7], big)\n}", "println(\"{f()}\")"),
    "a function that loops, and a change": ("E0377", LIST + EACH + "val f: func() -> Void = func() { each(func(h: *Holder) { grow() }) }", "f()"),
    "a lambda that makes it again": (None, "val f: func() -> Int = func() -> Int {\n    var p = G.cell()\n    G = mk(3)\n    p = G.cell()\n    return p.v\n}", "println(\"{f()}\")"),
    "a lambda that frees last": (None, "val f: func() -> Int = func() -> Int {\n    val h = heap Cell(1, [2])\n    val n = h.v\n    free h\n    return n\n}", "println(\"{f()}\")"),
}


def call(cmd, cwd, limit=300):
    got = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, errors="replace", timeout=limit)
    return got.returncode, got.stdout + got.stderr


def moved(source, given):
    """The program with the body of `main` in a lambda, or None."""
    at = MAIN.search(source)
    end = END.search(source, at.end()) if at else None
    if not end:
        return None
    before = re.sub(r"//iron:borrow\s*\Z", "", source[:at.start()])
    body, after = source[at.end():end.end()], source[end.end():]
    if given:
        return (f"{before}func hand_back(f: func() -> Void) -> func() -> Void {{ return f }}\nfunc main() {{\n"
                f"    val moved_body: func() -> Void = hand_back(func() {{{body})\n    moved_body()\n}}\n{after}")
    return f"{before}val moved_body: func() -> Void = func() {{{body}{after}\nfunc main() {{ moved_body() }}\n"


def fixture(ironc, tmp, k, path):
    with open(path, encoding="utf-8", errors="replace") as f:
        source = f.read()
    verdicts = []
    for given in (True, False):
        text = moved(source, given)
        if text is None:
            return "skipped"
        name = os.path.join(tmp, f"f{k}_{int(given)}.iron")
        with open(name, "w", encoding="utf-8") as f:
            f.write(text)
        code, out = call([ironc, "check", "--borrow-check=on", name], tmp)
        verdicts.append(set(re.findall(r"^error\[(E\d+)\]", out, re.M)) if code else set())
    local, here = verdicts
    lost = (local & CODES) - here
    if "E0380" in here:   # the same race, told of a global
        lost -= {"E0379"}
    if lost:
        return f"{', '.join(sorted(lost))} in a local lambda, {', '.join(sorted(here)) or 'accepted'} in the initializer"
    return "rejected" if local else "accepted"


def written(ironc, tmp, k, want, globals_, body):
    path, exe = os.path.join(tmp, f"w{k}.iron"), os.path.join(tmp, f"w{k}")
    with open(path, "w") as f:
        f.write(f"{SHAPES}{globals_}\nfunc main() {{\n    {body}\n}}\n")
    code, out = call([ironc, "build", "--borrow-check=off", path, "-o", exe], tmp)
    if code:
        return "does not build: " + out[:500]
    code, out = call([exe], tmp)
    if bool(code) != bool(want):
        return f"ended with {code}: {out[:300]}"
    for mode in ("on", "strict"):
        code, out = call([ironc, "check", f"--borrow-check={mode}", path], tmp)
        if (f"error[{want}]" not in out) if want else code:
            return f"{mode}: " + (f"no {want}: " if want else "a good program is rejected: ") + out[:500]
    return "right"


def main():
    ironc, tests = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    paths = []
    for path in sorted(glob.glob(os.path.join(tests, "compile_fail", "borrow", "**", "*.iron"), recursive=True)):
        beside = path[:-5] + ".expected"
        if os.path.exists(beside):
            with open(beside, encoding="utf-8", errors="replace") as f:
                if re.search(r"E037[5689]", f.read()):
                    paths.append(path)
    bad = 0
    count = {"rejected": 0, "accepted": 0, "skipped": 0, "right": 0}
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(
            int(os.environ.get("IRON_TEST_JOBS", "4"))) as pool:
        jobs = [(name, pool.submit(written, ironc, tmp, k, *p)) for k, (name, p) in enumerate(PROGRAMS.items())]
        jobs += [(os.path.relpath(p, tests), pool.submit(fixture, ironc, tmp, k, p)) for k, p in enumerate(paths)]
        for name, job in jobs:
            verdict = job.result()
            if verdict in count:
                count[verdict] += 1
            else:
                bad += 1
                print(f"FAIL {name}: {verdict}")
    print(f"{count['right']} initializers as written; {count['rejected']} bodies rejected in both places, "
          f"{count['accepted']} accepted in a lambda, {count['skipped']} not moved, {bad} wrong")
    return 1 if bad or not count["rejected"] else 0


if __name__ == "__main__":
    sys.exit(main())
