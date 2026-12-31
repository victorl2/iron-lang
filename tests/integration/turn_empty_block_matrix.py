#!/usr/bin/env python3
"""A `copy` or `drop` block of a value that is not there (#3702).

The element a block writes is told by the value it runs on. For an optional
that is `null`, a list with nothing in it or an object made of such parts, no
value tells it, and the block does not run: that is not "the same element in
every turn". Each shape stands beside its twin with a value in it, which every
turn has the same of: a race, and an error of a build without the checker.

Usage: turn_empty_block_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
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
    return "race" if "error[E0380]" in out and out.count("error[") == 1 else "failed:\n" + out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    cells = [(b, name, body, some) for b in ("copy", "drop") for name, (some, body) in SHAPES.items()]
    cells += [("copy", "filled later", LATER, NONE), ("drop", "filled later", LATER, SOME)]
    bad = 0
    with tempfile.TemporaryDirectory() as where, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        got = pool.map(lambda c: verdict(a.ironc, where, c[0], c[1][0], c[1][2]), enumerate(cells))
        for (block, name, body, some), is_ in zip(cells, got):
            want = "race" if some else "accepted"
            if is_ != want:
                bad += 1
                print("%s, %s: want %s, got %s\n    %s" % (block, name, want, is_, body))
    print("turn_empty_block_matrix %s: %d cells, %d wrong" % ("FAILED" if bad else "OK", len(cells), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
