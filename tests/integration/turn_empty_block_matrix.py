#!/usr/bin/env python3
"""A `copy` or `drop` block of a value that is not there (#3702).

The element a block writes is told by the value it runs on. For an optional
that is `null`, a list with nothing in it or an object made of such parts, no
value tells it, and the block does not run: that is not "the same element in
every turn". Each shape stands beside its twin with a value in it, which every
turn has the same of: a race, and an error of a build without the checker.

A callee may still write by such an argument (`xs.len()`), one page for every
turn. The part of a value just made is moved out of it when that value owns
nothing, and is copied else.

Usage: turn_empty_block_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = """\
object Page {
    var n: Int
    init() { self.n = 0 }
}
var pages = [%s]
func hit(p: shared Page) { p.n += 1 }
func ev(n: Int) { hit(pages[n]) }
object Cp {
    var k: Int
    init(k: Int) { self.k = k }
    %s { ev(self.k) }
}
object Plain {
    val c: Cp?
    val n: Int
}
object Stores {
    var c: Cp?
    init(c: Cp?) { self.c = c }
}
object Makes {
    var c: Cp?
    init() { self.c = Cp(3) }
}
object Bx[T] {
    val v: T
}
enum En { S(Cp?), N }
object Bare {
    val c: Cp
    val n: Int
}
object Named {
    val c: Cp
    val s: String
}
object Lists {
    val c: Cp
    val xs: [Int]
}
object Ends {
    val k: Int
    drop { }
}
object Beside {
    val c: Cp
    val e: Ends
}
object Holds {
    val b: Bare
    drop { }
}
func bare(k: Int) -> Bare { return Bare(Cp(k), k) }
func named(k: Int) -> Named { return Named(Cp(k), "a{k}") }
func lists(k: Int) -> Lists { return Lists(Cp(k), [k]) }
func beside(k: Int) -> Beside { return Beside(Cp(k), Ends(k)) }
func holds(k: Int) -> Holds { return Holds(bare(k)) }
func length(xs: [Cp]) { hit(pages[xs.len()]) }
func number(o: Cp?) {
    var k = 3
    if o != null { k = o.k }
    hit(pages[k])
}
func either(o: Cp?, p: shared Page) {
    var q = p
    if o != null { q = pages[o.k] }
    hit(q)
}
func into(o: Cp?) -> Int {
    val p = o
    return 1
}
func through(o: Cp?) -> Int { return into(o) }
func main() {
    for i in range(8) parallel {
        val n = i * 2
%s
    }
}
""" % (", ".join(["shared Page()"] * 16), "%s", "%s")

NONE, SOME = False, True
SHAPES = {
    "null": (NONE, "val o: Cp? = null; val p = o"),
    "null, filled": (SOME, "val o: Cp? = Cp(3); val p = o"),
    "null, another name": (NONE, "val o: Cp? = null; val q = o; val p = q"),
    "filled before": (SOME, "var o: Cp? = null; o = Cp(3); val p = o"),
    "filled in a branch": (SOME, "var o: Cp? = null; if n >= 0 { o = Cp(3) }; val p = o"),
    "filled in the loop": (SOME, "var o: Cp? = null; for j in range(2) { val p = o; o = Cp(3) }"),
    "filled by a closure": (SOME, "var o: Cp? = null; val g = func() { o = Cp(3) }; g(); val p = o"),
    "field": (NONE, "val w = Plain(null, n); val p = w"),
    "field, filled": (SOME, "val w = Plain(Cp(3), n); val p = w"),
    "field, read": (NONE, "val w = Plain(null, n); val p = w.c"),
    "init": (NONE, "val w = Stores(null); val p = w"),
    "init, filled": (SOME, "val w = Stores(Cp(3)); val p = w"),
    "init, filled later": (SOME, "var w = Stores(null); w.c = Cp(3); val p = w"),
    "init that makes one": (SOME, "val w = Makes(); val p = w"),
    "generic": (NONE, "val b = Bx[Cp?](null); val p = b"),
    "tuple": (NONE, "val t: (Cp?, Int) = (null, 3); val p = t"),
    "tuple, filled": (SOME, "val t: (Cp?, Int) = (Cp(3), 3); val p = t"),
    "list of null": (NONE, "val xs: [Cp?] = [null, null]; val p = xs[0]"),
    "list, filled": (SOME, "val xs: [Cp?] = [null, Cp(3)]; val p = xs[1]"),
    "list, pushed": (SOME, "var xs: [Cp?] = [null]; xs.push(Cp(3)); val p = xs[1]"),
    "empty list": (NONE, "val xs: [Cp] = []; val ys = xs.copy()"),
    "enum": (NONE, "val e = En.S(null); val p = e"),
    "enum, filled": (SOME, "val e = En.S(Cp(3)); val p = e"),
    "argument": (NONE, "val s = into(null)"),
    "argument, filled": (SOME, "val s = into(Cp(3))"),
    "argument, two deep": (NONE, "val o: Cp? = null; val s = through(o)"),
    "argument, two deep, filled": (SOME, "val o: Cp? = Cp(3); val s = through(o)"),
}
# What a callee does with an argument that has no value in it, in both blocks.
CALLED = {
    "length of an empty list": "val xs: [Cp] = []; length(xs)",
    "a number for null": "number(null)",
    "another object for null": "either(null, pages[3])",
}
# A part of a value just made: is it copied out?
PARTS = {
    "part": (NONE, "val p = bare(3).c"),
    "part beside a String": (SOME, "val p = named(3).c"),
    "part beside a list": (SOME, "val p = lists(3).c"),
    "part beside one that ends": (SOME, "val p = beside(3).c"),
    "part of a part of one that ends": (SOME, "val p = holds(3).b.c"),
    "part beside a String, own": (NONE, "val p = named(n).c"),
}
# Correct, and refused: that the argument is empty is not told to the callee,
# and the block there is one of an unknown value (#4073).
REFUSED = {("copy", "init"), ("copy", "argument"), ("copy", "argument, two deep"),
           ("drop", "argument"), ("drop", "argument, two deep")}
# The value is there after the copy: only its end is a race.
LATER = "var o: Cp? = null; val p = o; o = Cp(3)"


def verdict(ironc, where, number, block, body):
    path = os.path.join(where, "p%d.iron" % number)
    lines = "\n".join("        " + s for s in body.split("; "))
    with open(path, "w") as f:
        f.write(PRELUDE % (block, lines))
    r = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True)
    out = r.stdout + r.stderr
    if r.returncode == 0:
        return "accepted"
    # (E0380 is this rule. A value lent to a call may be refused beside it.)
    codes = set(re.findall(r"error\[(E\d+)\]", out))
    return "race" if "E0380" in codes and codes <= {"E0379", "E0380"} else "failed:\n" + out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    cells = [(b, name, body, some) for b in ("copy", "drop") for name, (some, body) in SHAPES.items()]
    cells += [("copy", "filled later", LATER, NONE), ("drop", "filled later", LATER, SOME)]
    cells += [(b, name, body, SOME) for b in ("copy", "drop") for name, body in CALLED.items()]
    cells += [("copy", name, body, some) for name, (some, body) in PARTS.items()]
    bad = 0
    with tempfile.TemporaryDirectory() as where, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        got = pool.map(lambda c: verdict(a.ironc, where, c[0], c[1][0], c[1][2]), enumerate(cells))
        for (block, name, body, some), is_ in zip(cells, got):
            known = (block, name) in REFUSED
            want = "race" if some or known else "accepted"
            if is_ != want:
                bad += 1
                print("%s, %s: want %s%s, got %s\n    %s" % (block, name, want, " (known false refusal: take it off)" if known else "", is_, body))
    print("turn_empty_block_matrix %s: %d cells, %d of them known false refusals, %d wrong"
          % ("FAILED" if bad else "OK", len(cells), len(REFUSED), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
