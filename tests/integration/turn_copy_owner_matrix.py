#!/usr/bin/env python3
"""How often a value is copied that a `return` or a new object gives (#4115).

`return x` of a local moves it, or copies it: that is up to whether its type
has something to drop (a list, a String, a handle, a `drop` block), to who else
has the name, and to a `defer` that names it. A field is moved out of a value
with no name, and copied out when that has to be dropped. `get_unchecked` of a
list copies as `get` does. Each shape here is written for four types whose
`copy` block counts:

    out       others can see the block: it looks into a lock
    self      nobody can
    drop      the same with a `drop` block
    outdrop   and `out` with one

The program says the count. A turn writes the page of that count, and another
one the same page (refused with E0380, or not followed) or all the others
(accepted, or the pass takes the count for another one).

Usage: turn_copy_owner_matrix.py IRONC [--jobs N] [--kind KIND] [--show]
"""
import argparse
import concurrent.futures
import os
import re
import sys
import tempfile

import turn_copy_value_matrix as value

PAGES = 6
KINDS = {"out": 0.95, "self": 0.35, "drop": 0.3, "outdrop": 0.95}   # and the part that is followed at the least

HEAD = """object Page {
    var n: Int
    init() { self.n = 0 }
}
func hit(p: shared Page) { p.n += 1 }
val pages = [shared Page(), shared Page(), shared Page(), shared Page(), shared Page(), shared Page()]
func wr(n: Int) { hit(pages[n]) }
val AT = Mutex(0)
object C {
    var g: Int
    var k: Int
    init() {
        self.g = 0
        self.k = 1
    }
    copy {%s}
%s}
enum E {
    A(C),
    N
}
object Many {
    var c: C
    var o: C?
    var e: E
    var r: Result[C, String]
    var t: (C, Int)
    var xs: [C]
    init(c: C) {
        self.c = c
        self.o = c
        self.e = E.A(c)
        self.r = Result.Ok(c)
        self.t = (c, 1)
        self.xs = [c]
    }
    func l() -> C? { return self.o }
}
object Outer {
    var l: Many
    init(c: C) { self.l = Many(c) }
}
object Plain {
    var c: C
    var o: C?
    init(c: C) {
        self.c = c
        self.o = c
    }
}
object Around {
    var p: Plain
    init(c: C) { self.p = Plain(c) }
}
func mkp(c: C) -> Plain {
    var p = Plain(c)
    p.c = Many(c).c
    return p
}
enum X {
    A(C),
    S(String),
    N
}
func xe(c: C) -> X {
    val x = X.A(c)
    return x
}
func xg(e: X) -> Int {
    match e {
        X.A(x) -> { return x.g }
        X.S(s) -> { return 5 }
        X.N -> { return 5 }
    }
}
func ts(c: C) -> (C, String) {
    val t = (c, "a")
    return t
}
func sn(c: C) -> C? {
    var t: C? = null
    t = c
    if t == null { return null }
    return t
}
func og(o: C?) -> Int {
    if o != null { return o.g }
    return 5
}
func eg(e: E) -> Int {
    match e {
        E.A(x) -> { return x.g }
        E.N -> { return 5 }
    }
}
func rg(r: Result[C, String]) -> Int {
    match r {
        Result.Ok(x) -> { return x.g }
        Result.Err(e) -> { return 5 }
    }
}
func tg(t: (C, Int)) -> Int {\n    val (x, y) = t\n    return x.g\n}
func cg(c: C) -> Int { return c.g }
func mk(c: C) -> Many { return Many(c) }
func nop(c: C) { }
func ok(c: C) -> Result[C, String] { return Result.Ok(c) }
func okl(c: C) -> Result[C, String] {
    val r: Result[C, String] = Result.Ok(c)
    return r
}
func okv(c: C) -> Result[C, String] {
    var r: Result[C, String] = Result.Ok(c)
    return r
}
func el(c: C) -> E {
    val r = E.A(c)
    return r
}
func ol(c: C) -> C? {
    val r: C? = c
    return r
}
func tl(c: C) -> (C, Int) {
    val r = (c, 1)
    return r
}
func by(c: C) -> Int { return c.g }
func tr4(c: C) -> Result[Int, String] { return Result.Ok(by(try okl(c))) }
func tr1(c: C) -> Result[C, String] {
    val x = try okl(c)
    return Result.Ok(x)
}
func tr6(c: C) -> Result[Int, String] {
    val x = try ok(c)
    return Result.Ok(x.g)
}
func tr5(r: Result[C, String]) -> Result[C, String] { return Result.Ok(try r) }
func ri(r: Result[Int, String]) -> Int {
    match r {
        Result.Ok(x) -> { return x }
        Result.Err(e) -> { return 5 }
    }
}
func dv(c: C) -> C {
    var d = c
    defer nop(d)
    return d
}
func dl(c: C) -> C {
    val d = c
    defer nop(d)
    return d
}
func db(c: C) -> C {
    var d = c
    defer { nop(d) }
    return d
}
func dn(c: C) -> C {
    var d = c
    defer nop(c)
    return d
}
func dw(c: C) -> C {
    var d = c
    if AT.lock().get() == 7 { return d }
    defer nop(d)
    return d
}
func de(c: C) -> C {
    var d = c
    if true {
        defer nop(d)
    }
    return d
}
func dopt(c: C) -> C? {
    var d: C? = c
    defer nop(c)
    if d != null { return d }
    return null
}
func dop2(c: C) -> C? {
    var d: C? = c
    defer { if d != null { nop(d) } }
    if d != null { return d }
    return null
}
"""

# What a turn does with `c`, and the count that it asks for.
SHAPES = [
    ("val a = Many(c).c", "cg(a)"),
    ("val a = mk(c).c", "cg(a)"),
    ("", "cg(Many(c).c)"),
    ("val l = Many(c)\nval a = l.c", "cg(a)"),
    ("val l = shared Many(c)\nval a = l.c", "cg(a)"),
    ("val a = (shared Many(c)).c", "cg(a)"),
    ("val a = Many(c).o", "og(a)"),
    ("val a = mk(c).o", "og(a)"),
    ("", "og(Many(c).o)"),
    ("val l = Many(c)\nval a = l.o", "og(a)"),
    ("val l = shared Many(c)\nval a = l.o", "og(a)"),
    ("val a = (shared Many(c)).o", "og(a)"),
    ("val a = Many(c).e", "eg(a)"),
    ("val a = mk(c).e", "eg(a)"),
    ("", "eg(Many(c).e)"),
    ("val l = Many(c)\nval a = l.e", "eg(a)"),
    ("val l = shared Many(c)\nval a = l.e", "eg(a)"),
    ("val a = (shared Many(c)).e", "eg(a)"),
    ("val a = Many(c).r", "rg(a)"),
    ("val a = mk(c).r", "rg(a)"),
    ("", "rg(Many(c).r)"),
    ("val l = Many(c)\nval a = l.r", "rg(a)"),
    ("val l = shared Many(c)\nval a = l.r", "rg(a)"),
    ("val a = (shared Many(c)).r", "rg(a)"),
    ("val a = Many(c).t", "tg(a)"),
    ("val a = mk(c).t", "tg(a)"),
    ("", "tg(Many(c).t)"),
    ("val l = Many(c)\nval a = l.t", "tg(a)"),
    ("val l = shared Many(c)\nval a = l.t", "tg(a)"),
    ("val a = (shared Many(c)).t", "tg(a)"),
    ("val q = ok(c)", "rg(q)"),
    ("val q = okl(c)", "rg(q)"),
    ("val q = okv(c)", "rg(q)"),
    ("val q = el(c)", "eg(q)"),
    ("val q = ol(c)", "og(q)"),
    ("val q = tl(c)", "tg(q)"),
    ("val q = tr4(c)", "ri(q)"),
    ("val q = tr1(c)", "rg(q)"),
    ("val q = tr6(c)", "ri(q)"),
    ("val q = dv(c)", "cg(q)"),
    ("val q = dl(c)", "cg(q)"),
    ("val q = db(c)", "cg(q)"),
    ("val q = dn(c)", "cg(q)"),
    ("val q = dw(c)", "cg(q)"),
    ("val q = de(c)", "cg(q)"),
    ("val q = dopt(c)", "og(q)"),
    ("val q = dop2(c)", "og(q)"),
    ("", "rg(ok(c))"),
    ("", "rg(okl(c))"),
    ("", "ri(tr4(c))"),
    ("", "cg(dv(c))"),
    ("val r = ok(c)\nval q = tr5(r)", "rg(q)"),
    ("val r = ok(c)\nval q = r", "rg(q)"),
    ("var xs = [C(), C()]\nxs.set(0, xs[1])", "cg(xs[0])"),
    ("var xs = [C(), C()]\nval b = xs.get_unchecked(0)", "b.g"),
    ("var xs = [C(), C()]\n", "xs.get_unchecked(0).g"),
    ("var xs = [C(), C()]\n", "cg(xs.get_unchecked(0))"),
    ("var xs = [C(), C()]\nval b = xs.get(0)", "b.g"),
    ("var xs = [C(), C()]\n", "cg(xs.get(0))"),
    ("var xs = [C(), C()]\nxs.set_unchecked(1, xs[0])", "xs[1].g"),
    ("var xs = [C(), C()]\nxs.set_unchecked(1, xs.get_unchecked(0))", "xs[1].g"),
    ("var xs = [C(), C()]\nxs.set(1, xs.get(0))", "xs[1].g"),
    ("var xs = [C(), C()]\nxs.push(xs.get_unchecked(0))", "xs[2].g"),
    ("var xs = [C(), C()]\nvar b = C()\nb = xs.get_unchecked(0)", "b.g"),
    ("var xs = [C(), C()]\nval b = [xs.get_unchecked(0)]", "b[0].g"),
    ("var xs = [C(), C()]\nval b = Many(xs.get_unchecked(0))", "b.c.g"),
    ("var xs = [C(), C()]\nval b = xs.get_unchecked(0)\nval d = b", "d.g"),
    ("var xs = [C(), C()]\nfor x in xs { xs[0].k = 3 }\nval q = xs.pop()", "og(q)"),
    ("val a = Many(c).c.copy()", "a.g"),
    ("val a = mk(c).o.copy()", "og(a)"),
    ("val a = Outer(c).l.c", "a.g"),
    ("val a = Outer(c).l.o", "og(a)"),
    ("val a = Around(c).p.c", "a.g"),
    ("val a = Around(c).p.o", "og(a)"),
    ("", "cg(Outer(c).l.c)"),
    ("val a = Plain(c).c", "a.g"),
    ("val a = Plain(c).o", "og(a)"),
    ("val a = Plain(c).c.copy()", "a.g"),
    ("var t = 5\nmatch Many(c).e {\n    E.A(x) -> { t = x.g }\n    E.N -> { }\n}", "t"),
    ("val a = mkp(c)", "a.c.g"),
    ("val a = Many(c).l()", "og(a)"),
    ("val a = [Many(c).c]", "a[0].g"),
    ("var a = C()\na = Many(c).c", "a.g"),
    ("val a = Plain(Many(c).c)", "a.c.g"),
    ("val (a, b) = tl(c)", "a.g"),
    ("val (a, b) = (c, 1)", "a.g"),
    ("val (a, b) = Many(c).t", "a.g"),
    ("val (a, b) = mk(c).t", "a.g"),
    ("val (a, b) = ts(c)", "a.g"),
    ("val q = sn(c)", "og(q)"),
    ("val q = xe(c)", "xg(q)"),
    ("val q = ts(c)\nval (a, b) = q", "a.g"),
    ("", "og(sn(c))"),
]


def head(kind):
    block = " self.g += 1 " if "out" not in kind else "\n        self.g += 1\n        if AT.lock().get() == 5 { self.g = 9 }\n    "
    return HEAD % (block, "    drop { self.k = 0 }\n" if "drop" in kind else "")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--kind", choices=KINDS, action="append")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    bad, silent, kinds = [], {k: 0 for k in a.kind or KINDS}, a.kind or list(KINDS)

    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        def counts(kind):
            """The counts of all shapes, by one program for each kind."""
            path = os.path.join(tmp, kind + ".iron")
            with open(path, "w") as f:
                f.write(head(kind) + "".join("func shape%d() {\n    val c = C()\n%s    println(\"@%d {%s}\")\n}\n" % (k, value.indent(body, 4), k, count) for k, (body, count) in enumerate(SHAPES)) +
                        "func main() {\n" + "".join("    shape%d()\n" % k for k in range(len(SHAPES))) + "}\n")
            code, out = value.call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
            if code:
                sys.exit("the shapes do not build:\n" + out[:3000])
            code, out = value.call([path + ".out"])
            found = dict(re.findall(r"^@(\d+) (\d+)$", out, re.M))
            if code or len(found) != len(SHAPES):
                sys.exit("the shapes do not run to the end:\n" + out[-1000:])
            return {int(k): int(v) for k, v in found.items()}

        told = dict(zip(kinds, ex.map(counts, kinds)))

        def cell(job):
            kind, k, same = job
            body, count = SHAPES[k]
            pages = [p for p in range(PAGES) if (p == told[kind][k]) == same]
            text = head(kind) + "func main() {\n    for i in range(2) parallel {\n        if i == 0 {\n            val c = C()\n%s            wr(%s)\n        } else {\n%s        }\n    }\n}\n" % (
                value.indent(body, 12), count, "".join("            wr(%d + i)\n" % (p - 1) for p in pages))
            return value.refused(ironc, os.path.join(tmp, "%s%d%d.iron" % (kind, k, same)), text)

        jobs = [(kind, k, same) for kind in kinds for k in range(len(SHAPES)) for same in (True, False)]
        for (kind, k, same), (is_refused, out) in zip(jobs, ex.map(cell, jobs)):
            what = "%s: %s; %s, which is %d" % (kind, SHAPES[k][0].replace("\n", "; "), SHAPES[k][1], told[kind][k])
            if is_refused is None:
                bad.append(what + ": another error: " + out[:600])
            elif is_refused and not same:
                bad.append(what + ": taken to be another count")
            elif same and not is_refused:
                silent[kind] += 1
                if a.show:
                    print("not followed: " + what)
    for kind in kinds:
        if len(SHAPES) - silent[kind] < KINDS[kind] * len(SHAPES):
            bad.append("%s: only %d of %d are followed" % (kind, len(SHAPES) - silent[kind], len(SHAPES)))
    for line in bad:
        print(line)
    print("turn_copy_owner_matrix %s: %d shapes, followed: %s; %d wrong" % ("FAILED" if bad else "OK", len(SHAPES), ", ".join("%s %d" % (k, len(SHAPES) - silent[k]) for k in kinds), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
