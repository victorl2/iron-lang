#!/usr/bin/env python3
"""The matrix of #3198: a write through a `var` view parameter that the
function also gives another view.

`m[0].label = name(77)` in a function whose `m` is `var m: ViewMut[Kid]` frees
what a view of that field reads, and the caller, or the function itself, may
hold one. The function may also assign `m`, before the write or after it, and
the write is then through the view the caller gave or through the new one.

How `m` is given another view (HOW), and how many lists down that one is:
    slice     `m = m.slice(0, 1)`             same      a function returns it
    subs      `m = m[0].subs.view_mut()`      call      a function returns that
    other     a second view parameter         step      a callee with a `var` parameter assigns it
    twice     two lists down, in two steps    cursor    the same, in a loop
    around    through a local: `var q = m`, `m = q.slice(0, 1)`

When it writes (ORDER): `before` the assignment, `after` it, `cond` (after one
that is made on one path) and `every` (before and after). What the write is
(WRITE): a field given another value, `+=` on it, the element given another
value, a list in the element emptied, and the view or its element given to a
callee that does the first. And who does it (ROUTE):
    direct    the function that holds the view    callee    one it hands `m` to
    method    a method it hands `m` to            init      an `init` it hands `m` to

Every cell is a program that is E0377 in the three modes, and that reads freed
memory under valgrind when it is built without the rule. Its near miss reads a
field that is not written: it is accepted and runs clean. Where `m` may be a view
taken through itself (holds_itself) the view check of one function takes the
write to end `m`: E0370, in the near miss too. PROGRAMS are shapes that are not a
product of these.

`--part K/N` checks every Nth cell from the Kth on, to split a run.

Usage: view_param_assigned_matrix.py IRONC [--full] [--only SUBSTRING] [--part K/N]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

DECLS = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Kid {
    var label: String
    var title: String
    var marks: [String]
    var subs: [Kid]
    init(i: Int) {
        self.label = name(i)
        self.title = name(i + 10)
        self.marks = [name(i + 20)]
        self.subs = []
    }
}
func same(var p: ViewMut[Kid]) -> ViewMut[Kid] { return p.slice(0, 1) }
func subs_mut(var p: ViewMut[Kid]) -> ViewMut[Kid] { return p[0].subs.view_mut() }
func step(var p: ViewMut[Kid]) { p = p[0].subs.view_mut() }
func put(p: ViewMut[Kid]) { p[0].label = name(78) }
func touch(var k: Kid) { k.label = name(79) }
var g: [Kid] = [Kid(1)]
"""
# The lines that assign `m`, and how many lists down it is then.
HOW = {
    "slice": (["m = m.slice(0, 1)"], 0),
    "same": (["m = same(m)"], 0),
    "other": (["m = n"], 0),
    "around": (["var q = m", "m = q.slice(0, 1)"], 0),
    "subs": (["m = m[0].subs.view_mut()"], 1),
    "call": (["m = subs_mut(m)"], 1),
    "step": (["step(m)"], 1),
    "twice": (["m = m[0].subs.view_mut()", "m = m[0].subs.view_mut()"], 2),
    "cursor": (["var i = 0", "while i < 2 {", "    m = m[0].subs.view_mut()", "    i += 1", "}"], 2),
}
WRITE = {
    "field": "m[0].label = name(77)",
    "append": "m[0].label += name(77)",
    "elem": "m[0] = Kid(77)",
    "clear": "m[0].marks.clear()",
    "put": "put(m)",
    "touch": "touch(m[0])",
}
ORDER = ["before", "after", "cond", "every"]
ROUTE = ["direct", "callee", "method", "init"]
MAIN = """func main() {
    g[0].subs.push(Kid(2))
    g[0].subs[0].subs.push(Kid(3))
    g[0].subs[0].subs[0].subs.push(Kid(4))
    var v = g.view_mut()
"""
SIG = "var m: ViewMut[Kid], n: ViewMut[Kid], flag: Bool"


def indent(lines, n):
    return "".join("    " * n + line + "\n" for line in lines)


def program(how, write, order, route, kind):
    assign, down = HOW[how]
    w = WRITE[write]
    if order == "before":
        body = [w] + assign
    elif order == "after":
        body = assign + [w]
    elif order == "every":
        body = [w] + assign + [w]
    else:
        body = ["if flag {"] + ["    " + a for a in assign] + ["}", w]
    held = "g[0]" + ".subs[0]" * (0 if order == "before" else down)
    if kind == "near":
        held += ".title.bytes()"
    else:
        held += ".marks[0].bytes()" if write == "clear" else ".label.bytes()"
    take, read = [f"val b = {held}"], ['println("{b[0]}")']
    s = DECLS
    if route == "direct":
        s += f"func uses({SIG}) {{\n{indent(take + body + read, 1)}}}\n"
    else:
        call = "inner(m, n, flag)"
        if route == "callee":
            s += f"func inner({SIG}) {{\n{indent(body, 1)}}}\n"
        elif route == "method":
            s += (f"object Worker {{\n    val x: Int\n    func inner({SIG}) {{\n{indent(body, 2)}    }}\n}}\n")
            call = "w.inner(m, n, flag)"
        else:
            s += (f"object Worker {{\n    var x: Int\n    init({SIG}) {{\n        self.x = 1\n{indent(body, 2)}    }}\n}}\n")
            call = "val w = Worker(m, n, flag)"
        pre = ["var w = Worker(1)"] if route == "method" else []
        s += f"func uses({SIG}) {{\n{indent(pre + take + [call] + read, 1)}}}\n"
    return s + MAIN + "    uses(v, v, true)\n}\n"


# Lines before `uses(m)`, the list whose element is read, and what `uses` does
# between the view and the read.
INNER = "func inner(var m: ViewMut[Kid]) {{\n{}}}\n"
LIST_WRITE = "    m[0].label = name(77)\n"
PROGRAMS = {
    "recursive": (INNER.format("    if m.len() > 0 {\n        m[0].label = name(77)\n"
                               "        m = m[0].subs.view_mut()\n        inner(m)\n    }\n"),
                  "g[0].subs[0].subs[0]", ["inner(m)"]),
    "arm": (INNER.format("    match g.len() {\n        1 -> { m[0].label = name(77) }\n"
                         "        else -> { }\n    }\n    m = m.slice(0, 1)\n"), "g[0]", ["inner(m)"]),
    "exchanged": ("", "g[0]", ["var q = m.slice(0, 1)", "val t = m", "m = q", "q = t",
                               "q[0].label = name(77)"]),
    "lambda": ("", "g[0]", ["val f = func(p: ViewMut[Kid]) { p[0].label = name(77) }", "f(m)",
                            "m = m.slice(0, 1)"]),
    "returns": ("func inner(var m: ViewMut[Kid]) -> Int {\n" + LIST_WRITE +
                "    m = m.slice(0, 1)\n    return m.len()\n}\n", "g[0]",
                ["val z = inner(m)", "println(\"{z}\")"]),
    "stepped": ("", "g[0].subs[0].subs[0]", ["var i = 0", "while i < 2 {", "    step(m)", "    i += 1",
                                             "}", "m[0].label = name(77)"]),
    "helped": ("", "g[0].subs[0].subs[0]", ["var i = 0", "while i < 2 {", "    m = subs_mut(m)",
                                            "    i += 1", "}", "m[0].label = name(77)"]),
}


def special(name, kind):
    before, held, lines = PROGRAMS[name]
    field = "title" if kind == "near" else "label"
    body = [f"val b = {held}.{field}.bytes()"] + lines + ['println("{b[0]}")']
    return (DECLS + before + f"func uses(var m: ViewMut[Kid]) {{\n{indent(body, 1)}}}\n" + MAIN +
            "    uses(v)\n}\n")


def holds_itself(cell):
    if len(cell) == 2:
        return False
    how, write, order = cell[:3]
    return how == "cursor" or (order == "cond" and how in ("subs", "call", "step", "twice") and
                               write in ("elem", "put", "touch"))


def all_cells():
    return [(h, w, o, r, k) for h in HOW for w in WRITE for o in ORDER for r in ROUTE
            for k in ("break", "near") if not (w == "elem" and k == "near")] + [
            (p, k) for p in PROGRAMS for k in ("break", "near")]


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def observe(ironc, work, cell, runs):
    """A failure of the cell, or None."""
    name = "_".join(cell)
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(special(*cell) if len(cell) == 2 else program(*cell))
    want = ["accept" if cell[-1] == "near" else "E0377"]
    if holds_itself(cell):
        want += ["E0370", "E0370+E0377"]
    for mode in ([], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        got = "accept" if rc == 0 else \
            "+".join(sorted(set(re.findall(r"error\[(E\d+)\]", out)))) or f"rc={rc}"
        if got not in want:
            return f"{name}: {got}, expected {' or '.join(want)} ({' '.join(mode) or 'default'})"
    if not runs or holds_itself(cell):   # (E0370 has no switch.)
        return None
    rc, out = run([ironc, "build", "--no-borrow-check", path, "-o", name + ".bin"], work)
    if rc != 0:
        return f"{name}: does not build without the rule:\n{out[:2000]}"
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, name + ".bin")],
                  work)
    fails = bool(re.search(r"Invalid (read|write)", out)) or rc != 0
    if cell[-1] == "break" and not fails:
        return f"{name}: rejected, and runs clean without the rule"
    if cell[-1] == "near" and fails:
        return f"{name}: a near miss that is wrong at run time\n{out[:2000]}"
    return None


def checked(i, cell):
    """The cells of a run without --full: the plain write in every shape, and
    of the other writes every third cell."""
    return len(cell) == 2 or cell[1] == "field" or i % 3 == 0


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    full = "--full" in sys.argv
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    cells = [c for i, c in enumerate(all_cells())
             if (full or checked(i, c)) and only in "_".join(c)]
    if "--part" in sys.argv:
        k, n = (int(x) for x in sys.argv[sys.argv.index("--part") + 1].split("/"))
        cells = cells[k - 1::n]
    valgrind = shutil.which("valgrind") is not None
    runs = [valgrind and (full or len(c) == 2 or i % 8 == 0) for i, c in enumerate(cells)]
    with tempfile.TemporaryDirectory() as work:
        with concurrent.futures.ThreadPoolExecutor(max_workers=2 if "--part" in sys.argv else 4) as pool:
            results = list(pool.map(lambda a: observe(ironc, work, *a), zip(cells, runs)))
    failures = [r for r in results if r]
    for f in failures:
        print("FAIL: " + f)
    if failures:
        print(f"{len(failures)} of {len(cells)} cells fail")
        return 1
    broken = sum(1 for c in cells if c[-1] == "break")
    print(f"view_param_assigned_matrix OK ({len(cells)} cells: {broken} breaks, "
          f"{len(cells) - broken} near misses; {sum(r and not holds_itself(c) for r, c in zip(runs, cells))} run under valgrind)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
