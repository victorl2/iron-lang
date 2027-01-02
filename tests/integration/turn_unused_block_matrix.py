#!/usr/bin/env python3
"""A `copy` or `drop` block that no turn of a parallel `for` runs (#4353).

A function value may hold any value, so its type stands for every block of the
program. A copy of a function value runs none of them: the copies share what
was captured. Each loop hands on a function value, alone or inside another
value, and then calls it. UNUSED adds an object that no turn has a value of,
or a lambda with one in it that is never called, and that changes nothing of
what the turns do: a build without the checker refuses the loop where all
turns write one page (E0380), and accepts the twin where each has its own.

KNOWN: cells that are wrong, `name, page, unused`, with the open issue. One
that is right fails the test: take it off the list.

Usage: turn_unused_block_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = """object Page {
    var n: Int
    init() { self.n = 0 }
}
val pages: [shared Page] = [shared Page(), shared Page()]
var marks = 0
func hit(n: Int) {
    val p = pages[n]
    p.n += 1
}
func other(n: Int) {}
object Bf {
    val f: func(Int) -> Void
}
object Deep {
    val b: Bf
}
object Own {
    val f: func(Int) -> Void
    var k: Int
    init(f: func(Int) -> Void) {
        self.f = f
        self.k = 0
    }
    copy { self.k = 1 }
}
object Quiet {
    val f: func(Int) -> Void
    var k: Int
    init(f: func(Int) -> Void) {
        self.f = f
        self.k = 0
    }
    copy { }
}
object Gen[T] {
    val v: T
}
enum En { F(func(Int) -> Void), N }
interface Act {
    readonly func act(n: Int)
}
object Hit impl Act {
    val f: func(Int) -> Void
    readonly func act(n: Int) { self.f(n) }
}
object Wr {
    val a: Act
}
func keep(b: Bf) {
    val c = b
}
func ask(a: Act) {
    val c = a.copy()
}
val GF = hit
val GS = [hit, other]
val GB = Bf(hit)
val GH = shared Bf(hit)
func table() -> Map[Int, func(Int) -> Void] {
    var m = Map[Int, func(Int) -> Void]()
    m.put(0, hit)
    return m
}
val GM = table()
var gv: func(Int) -> Void = hit
func give() -> func(Int) -> Void { return hit }
func lam() -> func(Int) -> Void { return func(n: Int) { hit(n) } }
func holds(k: Int) -> func(Int) -> Void { return func(n: Int) { hit(n + k) } }
func same(f: func(Int) -> Void) -> func(Int) -> Void { return f }
func run(f: func(Int) -> Void, n: Int) { f(n) }
func start(f: func(Int) -> Void, n: Int) {
    val t = spawn("s") { f(n) }
    await t
}
func run_all(fs: [func(Int) -> Void], n: Int) { for f in fs { f(n) } }
func pair() -> (Int, func(Int) -> Void) { return (1, hit) }
func box() -> Bf { return Bf(hit) }
func boxed(b: Bf) -> Bf { return b }
func list() -> [func(Int) -> Void] { return [hit] }
"""

# What each turn does, which writes the page PG.
USES = {
    "result called": "give()(PG)",
    "result of a lambda": "lam()(PG)",
    "result that captured": "holds(0)(PG)",
    "val of a result": "val g = give()\n        g(PG)",
    "val of a name": "val g = hit\n        g(PG)",
    "val of a val": "val g = hit\n        val h = g\n        h(PG)",
    "val of a lambda": "val g = func(n: Int) { hit(n) }\n        val h = g\n        h(PG)",
    "val that captured": "val k = 0\n        val g = func(n: Int) { hit(n + k) }\n        val h = g\n        h(PG)",
    "var": "var g = give()\n        g = same(g)\n        g(PG)",
    "var set again": "var g: func(Int) -> Void = other\n        g = hit\n        g(PG)",
    "through a call": "same(hit)(PG)",
    "through two calls": "same(same(give()))(PG)",
    "given": "run(hit, PG)",
    "given, a val": "val g = give()\n        run(g, PG)",
    "given, a lambda": "val k = 0\n        run(func(n: Int) { hit(n + k) }, PG)",
    "global": "GF(PG)",
    "val of a global": "val g = GF\n        g(PG)",
    "val of a global var": "val g = gv\n        g(PG)",
    "global list": "GS[0](PG)",
    "val of a global list": "val g = GS[0]\n        g(PG)",
    "get of a global list": "val g = GS.get(0)\n        if g != null { g(PG) }",
    "global object": "GB.f(PG)",
    "val of a global object": "val b = GB\n        b.f(PG)",
    "val of a global field": "val g = GB.f\n        g(PG)",
    "global handle": "GH.f(PG)",
    "val of a global handle": "val g = GH.f\n        g(PG)",
    "global map": "val g = GM.get(0)\n        if g != null { g(PG) }",
    "list": "val fs = [hit]\n        fs[0](PG)",
    "list, val": "val fs = [hit, other]\n        val g = fs[0]\n        g(PG)",
    "list, loop": "val fs = [hit]\n        for f in fs { f(PG) }",
    "list, push": "var fs: [func(Int) -> Void] = []\n        fs.push(hit)\n        fs[0](PG)",
    "list, copy": "val fs = [hit]\n        val gs = fs.copy()\n        gs[0](PG)",
    "list, set": "var fs = [other]\n        fs[0] = hit\n        fs[0](PG)",
    "list, map": "val fs = [0].map(func(n: Int) -> func(Int) -> Void { return hit })\n        fs[0](PG)",
    "list, given": "run_all([hit], PG)",
    "list of a call": "list()[0](PG)",
    "fixed array": "val fs: [func(Int) -> Void; 2] = [hit, other]\n        val gs = fs\n        gs[0](PG)",
    "object": "val b = Bf(hit)\n        b.f(PG)",
    "object, val": "val b = Bf(hit)\n        val c = b\n        c.f(PG)",
    "object, field": "val b = Bf(hit)\n        val g = b.f\n        g(PG)",
    "object of a call": "box().f(PG)",
    "object through a call": "val b = Bf(hit)\n        boxed(b).f(PG)",
    "object in an object": "val d = Deep(Bf(hit))\n        val b = d.b\n        b.f(PG)",
    "object with a copy block": "val b = Own(hit)\n        val c = b\n        c.f(PG)",
    "object with an empty copy block": "val b = Quiet(hit)\n        val c = b\n        c.f(PG)",
    "generic object": "val b = Gen[func(Int) -> Void](hit)\n        val c = b\n        c.v(PG)",
    "handle": "val b = shared Bf(hit)\n        val c = b\n        c.f(PG)",
    "tuple, val": "val t = pair()\n        val u = t\n        val (a, g) = u\n        g(PG)",
    "tuple, taken apart": "val (a, g) = pair()\n        g(PG)",
    "enum": "val e = En.F(hit)\n        match e {\n            En.F(g) -> g(PG)\n            En.N -> {}\n        }",
    "enum, val": "val e = En.F(hit)\n        val d = e\n        match d {\n            En.F(g) -> g(PG)\n            En.N -> {}\n        }",
    "optional of a list": "val fs = [hit]\n        val g = fs.get(0)\n        if g != null { g(PG) }",
    "map": "var m = Map[Int, func(Int) -> Void]()\n        m.put(0, hit)\n        val g = m.get(0)\n        if g != null { g(PG) }",
    "map, loop": "var m = Map[Int, func(Int) -> Void]()\n        m.put(0, hit)\n        for (k, g) in m { g(PG) }",
    "interface": "val a: Act = Hit(hit)\n        a.act(PG)",
    "interface, list": "val xs: [Act] = [Hit(hit)]\n        xs[0].act(PG)",
    "captured": "val g = hit\n        val h = func(n: Int) { g(n) }\n        h(PG)",
    "captured object": "val b = Bf(hit)\n        val h = func(n: Int) { b.f(n) }\n        h(PG)",
    "task, awaited later": "val g = give()\n        val t = spawn(\"t\") { g(PG) }\n        other(i)\n        await t",
    "task, no handle": "val g = give()\n        spawn(\"t\") { g(PG) }",
    "task, two functions": "val g = give()\n        val h = other\n        val t = spawn(\"t\") {\n            h(i)\n            g(PG)\n        }\n        await t",
    "task, in a call": "start(hit, PG)",
    "task, in a call, a val": "val g = give()\n        start(g, PG)",
    "task, a list": "val fs = [hit]\n        val t = spawn(\"t\") { fs[0](PG) }\n        await t",
    "task, that captured": "val k = 0\n        val g = func(n: Int) { hit(n + k) }\n        val t = spawn(\"t\") { g(PG) }\n        await t",
    "task, two tasks": "val g = give()\n        val t = spawn(\"t\") { g(PG) }\n        val u = spawn(\"u\") { g(PG) }\n        await t\n        await u",
    "task": "val g = give()\n        val t = spawn(\"t\") { g(PG) }\n        await t",
}

# A value with a function in it is copied, and the turn goes on. (The function
# in a field is not in view for the rule that asks no turn, which refuses each
# call of it: these have none.)
COPIED = {
    "object": "val b = Bf(hit)\n        val c = b",
    "global object": "val c = GB",
    "object in an object": "val d = Deep(Bf(hit))\n        val c = d.b",
    "object with a lambda": "val k = 0\n        val b = Bf(func(n: Int) { hit(n + k) })\n        val c = b",
    "object with a copy block": "val b = Own(hit)\n        val c = b",
    "object with an empty copy block": "val b = Quiet(hit)\n        val c = b",
    "object through a call": "val c = boxed(Bf(hit))",
    "object given": "val b = Bf(hit)\n        keep(b)",
    "generic object": "val b = Gen[func(Int) -> Void](hit)\n        val c = b",
    "handle": "val b = shared Bf(hit)\n        val c = b",
    "global handle": "val c = GH",
    "field of a handle": "val c = GH.f",
    "list of objects": "val bs = [Bf(hit)]\n        val c = bs[0]",
    "list of objects, copy": "val bs = [Bf(hit)]\n        val c = bs.copy()",
    "list of objects, push": "val b = Bf(hit)\n        var bs: [Bf] = []\n        bs.push(b)",
    "list of objects, loop": "val bs = [Bf(hit)]\n        for b in bs { val c = b }",
    "list of lists": "val fs = [[hit]]\n        val c = fs.copy()",
    "global list": "val c = GS.copy()",
    "fixed array": "val fs: [func(Int) -> Void; 2] = [hit, other]\n        val c = fs",
    "tuple": "val t = pair()\n        val c = t",
    "enum": "val e = En.F(hit)\n        val c = e",
    "enum, matched": "val e = En.F(hit)\n        match e {\n            En.F(g) -> { val c = g }\n            En.N -> {}\n        }",
    "map": "val c = GM.copy()",
    "map of objects": "var m = Map[Int, Bf]()\n        m.put(0, Bf(hit))\n        val c = m.get(0)",
    "interface": "val a: Act = Hit(hit)\n        val c = a.copy()",
    "interface, given": "val a: Act = Hit(hit)\n        ask(a)",
    "interface, list": "val xs: [Act] = [Hit(hit)]\n        val c = xs.copy()",
    "interface, object": "val a: Act = Hit(hit)\n        val w = Wr(a.copy())\n        val c = w.copy()",
    "captured object": "val b = Bf(hit)\n        val h = func() { val c = b }\n        h()",
    "task": "val b = Bf(hit)\n        val t = spawn(\"t\") { val c = b }\n        await t",
    "result of a task": "val t = spawn(\"t\") { return Bf(hit) }\n        val c = await t",
}
USES.update(("copied: " + name, use + "\n        hit(PG)") for name, use in COPIED.items())

# Correct loops that are refused with no block in the program too: the rule
# that asks no turn does not see the function in a field.
REFUSED = {
    "global object", "val of a global object", "val of a global field", "global handle",
    "val of a global handle", "object", "object, val", "object, field", "object of a call",
    "object through a call", "object in an object", "object with a copy block",
    "object with an empty copy block", "generic object", "handle", "interface", "interface, list",
    "captured object",
}

C = "object C {\n    var k: Int\n    init() { self.k = 0 }\n    %s\n}\n"
# An object no turn has a value of.
UNUSED = {
    "copy, same page": C % "copy { hit(self.k) }",
    "copy, a global": C % "copy { marks += 1 }",
    "drop, a global": C % "drop { marks += 1 }",
    "copy and drop": C % "copy { marks += 1 }\n    drop { marks += 1 }",
    "copy, itself": C % "copy { self.k = 1 }",
    "copy, interface": (C % "copy { marks += 1 }\n    readonly func act(n: Int) {}").replace("object C", "object C impl Act"),
    "copy, in a lambda": C % "copy { marks += 1 }" +
        "func never() -> func(Int) -> Void {\n    val c = C()\n    return func(n: Int) { val k = c.k + n }\n}\n",
    "drop, in a lambda": C % "drop { marks += 1 }" +
        "func never() -> func(Int) -> Void {\n    val c = C()\n    return func(n: Int) { val k = c.k + n }\n}\n",
}

# A function that hands on a function value is taken to run every block of the
# program, in the rule that asks no turn: correct loops that are refused.
HANDED_ON = [
    "copied: interface, given", "copied: object given", "copied: object through a call",
    "copied: object with a copy block", "copied: object with an empty copy block",
    "copied: tuple", "list of a call", "task, in a call", "task, in a call, a val",
    "through a call", "through two calls", "tuple, taken apart", "tuple, val", "var",
]
KNOWN = {(name, "own pages", what): "#4361" for name in HANDED_ON for what in UNUSED
         if what not in ("copy, same page", "copy, itself")}
KNOWN.update(((name, "own pages", "copy, interface"), "#4361")
             for name in ("copied: interface", "copied: interface, list", "copied: interface, object"))


def program(use, page, unused):
    return (HEAD + unused + "func main() {\n    for i in range(2) parallel {\n        " +
            use.replace("PG", page) + "\n    }\n    println(\"{pages[0].n}\")\n}\n")


def check(ironc, path, mode):
    p = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, errors="replace", timeout=120)
    return p.returncode, set(re.findall(r"error\[(E\d+)\]", p.stdout)), p.stdout


def cell(ironc, tmp, i, name, use):
    bad = []
    path = os.path.join(tmp, "u%d.iron" % i)
    for page, races in (("0", True), ("i", False)):
        for what, unused in [("none", "")] + list(UNUSED.items()):
            with open(path, "w") as f:
                f.write(program(use, page, unused))
            code, codes, text = check(ironc, path, "off")
            at = (name, "one page" if races else "own pages", what)
            right = codes == {"E0380"} if races or name in REFUSED else code == 0
            if right == (at in KNOWN):
                bad.append("%s, %s, %s: %s" % (at + ("in KNOWN and right: take it off" if right else
                           text[:500] if code else "accepted",)))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    bad = []
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for b in ex.map(lambda x: cell(ironc, tmp, x[0], *x[1]), enumerate(USES.items())):
            bad += b
    for b in bad:
        print(b)
    print("turn_unused_block_matrix %s: %d loops, %d cells, %d wrong"
          % ("FAILED" if bad else "OK", 2 * len(USES), 2 * len(USES) * (len(UNUSED) + 1), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
