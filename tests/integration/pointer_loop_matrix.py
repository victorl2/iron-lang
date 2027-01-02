#!/usr/bin/env python3
"""A `for` loop over a list behind a checked pointer, against what changes the
list under the name of the object it lies in (#2341).

The pointer leads to a field of an object: the program names the object as it
is, as an interface value, in a field of another object, as `self`, as a `var`
parameter, as a global or behind a `shared` handle. The pointer is the address
of the field or comes from a function. The loop is where the pointer is made,
in a callee that is given the pointer, or in a callee that runs a function.
Each program (a function of a batch that is compiled once) is built with the
checker off and run: one that stops at the pin of the loop must be refused
with `on` and with `strict`, by E0377 or, when the interface value itself is
replaced, by E0376, and by one error; one that runs to its end must be
accepted.

KNOWN says what is accepted and left to the pin, and OVER what is refused and
right to run, each with its reason.

    pointer_loop_matrix.py IRONC [--jobs N] [--only TEXT] [--list]
"""
import argparse, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """import os
interface Shape {
    func cell() -> *Cell
    func via() -> *Cell
    func loc() -> *Cell
    func pick(b: Bool) -> *Cell
    func grow()
    func twice()
    func add()
    func other()
    func poke()
    func only_circle()
    func each(f: func() -> Void)
}
object Cell {
    var v: Int
    var marks: [Int]
    init(v: Int, marks: [Int]) { self.v = v
        self.marks = marks.copy() }
}
object Square impl Shape {
    var pad: Int
    var k: Cell
    var z: Cell
    init() { self.pad = 1
        self.k = Cell(1, [1, 2])
        self.z = Cell(2, [3, 4]) }
@METHODS
    func only_circle() { self.pad = 2 }
}
object Circle impl Shape {
    var pad: Int
    var k: Cell
    var z: Cell
    init() { self.pad = 1
        self.k = Cell(5, [5, 6])
        self.z = Cell(6, [7, 8]) }
@METHODS
    func only_circle() { self.k = Cell(9, [9]) }
}
object Tri impl Shape {
    var a: Cell
    var z: Cell
    init() { self.a = Cell(5, [5, 6])
        self.z = Cell(6, [7, 8]) }
@TRI
    func only_circle() { self.z = Cell(9, [9]) }
}
object Kept { val p: *Cell }
object KeptBy {
    var p: *Cell
    init(p: *Cell) { self.p = p }
}
object Holder {
    var sh: Shape
    var sq: Square
    init(sh: Shape) { self.sh = sh.copy()
        self.sq = Square() }
    func cell() -> *Cell { return self.sh.cell() }
    func grow() { self.sh.grow() }
@SELF
}
object Bag {
    var k: Cell
    var z: Cell
    init() { self.k = Cell(1, [1, 2])
        self.z = Cell(2, [3, 4]) }
@METHODS
    func only_circle() { self.z = Cell(9, [9]) }
}
var gs: Shape = Square()
var gq = Square()
func of_shape(var s: Shape) -> *Cell { return s.cell() }
func of_square(var s: Square) -> *Cell { return s.k }
func same(p: *Cell) -> *Cell { return p }
func grow_shape(var s: Shape) { s.grow() }
func poke_shape(var s: Shape) { s.poke() }
func grow_square(var s: Square) { s.grow() }
func poke_square(var s: Square) { s.poke() }
func circle_shape(var s: Shape) { s.only_circle() }
func run(f: func() -> Void) { f() }
func walk(p: *Cell, f: func() -> Void) { for m in p.marks {
        f()
        println("{m}") } }
func over(p: *Cell, f: func() -> Void) { walk(p, f) }
func walk_grow(p: *Cell, var s: Shape) { for m in p.marks {
        s.grow()
        println("{m}") } }
func walk_other(p: *Cell, var s: Shape) { for m in p.marks {
        s.other()
        println("{m}") } }
func walk_grow_sq(p: *Cell, var s: Square) { for m in p.marks {
        s.grow()
        println("{m}") } }
func walk_other_sq(p: *Cell, var s: Square) { for m in p.marks {
        s.other()
        println("{m}") } }
"""
METHODS = """    func cell() -> *Cell { return self.k }
    func via() -> *Cell { return self.cell() }
    func loc() -> *Cell { val p: *Cell = self.k
        val q = p
        return q }
    func pick(b: Bool) -> *Cell { if b { return self.k }
        return self.z }
    func grow() { self.k = Cell(7, [7]) }
    func twice() { self.grow() }
    func add() { self.k.marks.push(8) }
    func other() { self.z = Cell(7, [7])
        self.z.marks.push(9) }
    func poke() { self.k.v = 3 }
    func each(f: func() -> Void) { val p = self.cell()
        for m in p.marks {
            f()
            println("{m}") } }"""

# Where the object is: (declarations, its name, interface or not, a second
# object of the same kind, the function the case is in)
OWNERS = {
    "local": ("var o = Square()\n    var w = Square()", "o", "square", "w", None),
    "iface": ("var o: Shape = Square()\n    var w: Shape = Square()", "o", "shape", "w", None),
    "other field iface": ("var o: Shape = Tri()\n    var w: Shape = Tri()", "o", "shape", "w", None),
    "field iface": ("var h = Holder(Square())\n    var w = Holder(Square())", "h.sh", "shape", "w.sh", None),
    "field": ("var h = Holder(Square())\n    var w = Holder(Square())", "h.sq", "square", "w.sq", None),
    "array": ("var h: [Square; 1] = [Square()]\n    var w: [Square; 1] = [Square()]", "h[0]", "square", "w[0]", None),
    "global": ("var w = Square()", "gq", "square", "w", None),
    "global iface": ("var w: Shape = Square()", "gs", "shape", "w", None),
    "shared": ("val o = shared Bag()\n    val w = shared Bag()", "o", "shared", "w", None),
    "self field": ("var w: Shape = Square()", "self.sh", "shape", "w", "self"),
    "self square": ("var w = Square()", "self.sq", "square", "w", "self"),
    "var param": ("var w: Shape = Square()", "s", "shape", "w", "s: Shape"),
    "var param sq": ("var w = Square()", "s", "square", "w", "s: Square"),
}
# How the pointer is made from `@`. None: only the address itself.
POINTERS = {
    "call": ("", "@.cell()"),
    "bound": ("val p = @.cell()", "p"),
    "copied": ("val q = @.cell()\n    val p = q", "p"),
    "var once": ("var p = @.cell()", "p"),
    "address": ("val p: *Cell = @.k", "p"),
    "via": ("val p = @.via()", "p"),
    "local in method": ("", "@.loc()"),
    "picked": ("val p = @.pick(true)", "p"),
    "function": ("", "#OF(@)"),
    "same": ("val p = same(@.cell())", "p"),
    "kept": ("val b = Kept(@.cell())", "b.p"),
    "kept by init": ("val b = KeptBy(@.cell())", "b.p"),
    "copy of pointer": ("val q = @.cell()\n    val p = q.copy()", "p"),
    "var twice": ("var p = $.cell()\n    p = @.cell()", "p"),
}
LOOPS = {
    "here": "for m in {p}.marks {{\n        {c}\n        println(\"{{m}}\") }}",
    "nested": "for m in {p}.marks {{\n        run(func() {{ {c} }})\n        println(\"{{m}}\") }}",
    "callee": "walk({p}, func() {{ {c} }})",
    "callee of callee": "over({p}, func() {{ {c} }})",
}
CHANGES = {
    "grow": "@.grow()",
    "twice": "@.twice()",
    "add": "@.add()",
    "helper": "grow#(@)",
    "helper of interface": "grow_shape(@)",
    "nothing": "println(\"-\")",
    "other field": "@.other()",
    "number": "@.poke()",
    "number in helper": "poke#(@)",
    "another object": "$.grow()",
    "other implementor": "@.only_circle()",
    "value": "@ = Square()",
    "field": "@.k = Cell(4, [4])",
    "list": "@.k.marks.push(4)",
    "shared copy": "val u = @\n        u.grow()",
    "other list": "@.z.marks.push(4)",
}
# Both in the callee, given the pointer and the object.
TOGETHER = {"walk_grow": "walk_grow#({p}, @)", "walk_other": "walk_other#({p}, @)"}
# The loop is in a method of the object.
INSIDE = ["grow", "other field", "another object", "other implementor", "number", "nothing"]
KNOWN = [("/ var twice /", "a `var` pointer that is assigned leads to one place or another (#2341)")]
OVER = [("/ picked /.*/ (other (field|list)|walk_other)$", "`pick` may return either field, and the loop holds both"),
        ("/ other implementor$", "the value may be a Circle, whose method replaces the list")]
PIN = ("list changed while", "stale pointer")
BATCH = 120


def programs():
    for on, (decl, name, kind, second, where) in OWNERS.items():
        def text(t):
            t = t.replace("#OF", "of_square" if kind == "square" else "of_shape")
            t = t.replace("walk_grow#", "walk_grow_sq" if kind == "square" else "walk_grow")
            t = t.replace("walk_other#", "walk_other_sq" if kind == "square" else "walk_other")
            t = t.replace("grow#", "grow_square" if kind == "square" else "grow_shape")
            t = t.replace("poke#", "poke_square" if kind == "square" else "poke_shape")
            return t.replace("@", name).replace("$", second)

        def fits(t):
            if kind == "shared" and ("#" in t or "= Square()" in t):
                return False
            if "grow_shape(" in t and kind != "square":
                return False
            if "val u = @" in t and kind != "shared":
                return False
            return kind != "shape" or "@.k" not in t and "@.z" not in t
        for cn in INSIDE:
            # (A closure that captures the owner is not given through an interface.)
            if kind != "shape" and fits(CHANGES[cn]):
                yield (on, "method", "each", cn), decl, text("@.each(func() { %s })" % CHANGES[cn]), where
        for pn, (make, p) in POINTERS.items():
            if not fits(make + p):
                continue
            for tn, t in TOGETHER.items():
                if kind != "shared" and "twice" not in pn:
                    yield (on, pn, "together", tn), decl, text(make + "\n    " + t.format(p=p)), where
            for ln, loop in LOOPS.items():
                if pn == "var twice" and ln != "here":
                    continue
                for cn, c in CHANGES.items():
                    if fits(c) and not (cn == "value" and where == "self"):
                        yield (on, pn, ln, cn), decl, text(make + "\n    " + loop.format(p=p, c=c)), where


def source(cases):
    """One program with each case as a function; the first line of each."""
    bodies, first, selfs = [], [], []
    for i, (_, decl, body, where) in enumerate(cases):
        if where == "self":
            selfs.append("    func in_%d() {\n    %s\n    %s\n    println(\"end\") }" % (i, decl, body))
            bodies.append("func case_%d() {\n    var h = Holder(Square())\n    h.in_%d() }\n" % (i, i))
        elif where:
            bodies.append("func in_%d(var %s) {\n    %s\n    %s\n    println(\"end\") }\n" % (i, where, decl, body) +
                          "func case_%d() {\n    var o: %s = Square()\n    in_%d(o) }\n" % (i, where.split(": ")[1], i))
        else:
            bodies.append("func case_%d() {\n    %s\n    %s\n    println(\"end\") }\n" % (i, decl, body))
    text = HEAD.replace("@METHODS", METHODS).replace("@TRI", METHODS.replace("self.k", "self.a")).replace("@SELF", "\n".join(selfs)) + "".join(bodies)
    text += "func main() {\n    val which = OS.env_or(\"CASE\", \"\")\n"
    text += "".join("    if which == \"%d\" { case_%d() }\n" % (i, i) for i in range(len(cases))) + "}\n"
    lines = {}
    for at, line in enumerate(text.split("\n"), 1):
        m = re.match(r"\s*func (?:in|case)_(\d+)\(", line)
        if m:
            lines[at] = int(m.group(1))
    return text, lines


def batch(ironc, tmp, env, at, cases):
    text, lines = source(cases)
    src = os.path.join(tmp, "b%d.iron" % at)
    with open(src, "w") as f:
        f.write(text)
    told = {}
    for mode in ("on", "strict"):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, src], capture_output=True, text=True, env=env)
        got = {}
        for m in re.finditer(r"error\[(E\d+)\]: (.*)\n\s*--> .*?:(\d+):\d+", r.stderr + r.stdout):
            before = [n for n in lines if n <= int(m.group(3))]
            if m.group(1) not in ("E0377", "E0376") or not before:
                return [(("batch", str(at)), "BROKEN", "%s:%s %s %s" % (src, m.group(3), m.group(1), m.group(2)))]
            got.setdefault(lines[max(before)], []).append(m.group(1) + " " + m.group(2))
        if (r.returncode != 0) != bool(got):
            return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:400])]
        told[mode] = got
    out = src[:-5]
    r = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", out], capture_output=True, text=True, env=env)
    if r.returncode:
        return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:400])]
    results = []
    for i, case in enumerate(cases):
        name = case[0]
        on, strict = told["on"].get(i, []), told["strict"].get(i, [])
        r = subprocess.run([out], capture_output=True, text=True, env=dict(env, CASE=str(i)))
        stops = r.returncode != 0
        key = " / ".join(name)
        if on != strict:
            results.append((name, "MODES", "%s %s" % (on, strict)))
        elif stops and not any(w in r.stderr for w in PIN) or not stops and "end" not in r.stdout:
            results.append((name, "BROKEN", r.stderr[:300]))
        elif stops and not on:
            results.append((name, "known" if any(re.search(k, key) for k, _ in KNOWN) else "MISSED", ""))
        elif on and not stops and on[0].startswith("E0376"):
            # The rule for the pointer itself, which takes `f(o)` to replace `o` (#2281).
            results.append((name, "stale", ""))
        elif on and not stops:
            results.append((name, "over" if any(re.search(k, key) for k, _ in OVER) else "REFUSED", on[0]))
        elif len(on) > 1:
            results.append((name, "TWICE", "; ".join(on)))
        else:
            results.append((name, "ok", "stops" if stops else "runs"))
    return results


def main():
    p = argparse.ArgumentParser()
    p.add_argument("ironc")
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--part", default="1/1", help="K/N: the K-th of N parts of the programs")
    p.add_argument("--list", action="store_true")
    p.add_argument("--only", default="")
    a = p.parse_args()
    ironc = os.path.abspath(a.ironc)
    todo = [x for x in programs() if a.only in " / ".join(x[0])]
    part, parts_of = map(int, a.part.split("/"))
    todo = todo[part - 1::parts_of]
    if a.list:
        for name, decl, body, where in todo:
            print("== " + " / ".join(name))
            if a.only:
                print("    " + decl + "\n    " + body)
        return 0
    env = dict(os.environ, IRON_OFFLINE="1")
    with tempfile.TemporaryDirectory() as tmp:
        with ThreadPoolExecutor(a.jobs) as pool:
            parts = pool.map(lambda b: batch(ironc, tmp, env, *b),
                             enumerate(todo[i:i + BATCH] for i in range(0, len(todo), BATCH)))
            got = [g for part in parts for g in part]
    bad = [g for g in got if g[1] not in ("ok", "known", "over", "stale")]
    for name, what, why in bad[:int(os.environ.get("SHOW", "40"))]:
        print(what, " / ".join(name), why)
    count = lambda what, why=None: sum(g[1] == what and (why is None or g[2] == why) for g in got)
    print("%d programs: %d stop and are refused, %d run and are accepted, %d left to the pin (known), "
          "%d refused and right (known), %d of those by the rule for the pointer (#2281), %d wrong" %
          (len(got), count("ok", "stops"), count("ok", "runs"), count("known"), count("over") + count("stale"), count("stale"), len(bad)))
    if bad or not got:
        return 1
    print("pointer_loop_matrix OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
