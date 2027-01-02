#!/usr/bin/env python3
"""What a closure reads of a `var` it captured is what the `var` holds when
the closure runs (#2338).

The closure is made while `p` points to a good object. `p` is then given a
pointer that goes stale, and the closure runs: E0376. Two correct twins stand
beside each program: the closure runs before the pointer goes stale, and `p`
is given a good pointer again before it runs. Every way a pointer goes stale
is crossed with every way the closure is held and run. OTHER has the programs
that do not come from the table.

Each program is checked with the borrow checker on and strict. With the
checker off the wrong ones must stop at run time and the others must print
what they say: a verdict that the run does not bear out fails.

    closure_shared_var_matrix.py IRONC [--jobs N] [--part K/N]
"""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """object World {
    var seed: Int
    init(seed: Int) { self.seed = seed }
}
interface Shape { func cell() -> *World }
object Sq impl Shape {
    var c: World
    init(n: Int) { self.c = World(n) }
    func cell() -> *World { return self.c }
}
object Rd impl Shape {
    val pad: Int
    var c: World
    init(n: Int) {
        self.pad = n
        self.c = World(n)
    }
    func cell() -> *World { return self.c }
}
object Kept { val w: World }
object Case { val f: func() -> Int }
object Outer { val b: Case }
interface Goes { readonly func go() -> Int }
object Runner impl Goes {
    val f: func() -> Int
    readonly func go() -> Int { return self.f() }
}
enum Held {
    Some(func() -> Int),
    None,
}
func shape(n: Int) -> Shape {
    if n % 2 == 0 { return Sq(n) }
    return Rd(n)
}
func apply(f: func() -> Int) -> Int { return f() }
func relay(f: func() -> Int) -> Int { return apply(f) }
func same(f: func() -> Int) -> func() -> Int { return f }
func open_box(b: Case) -> Int { return b.f() }
"""

# How the pointer in `p` goes stale: what is made first, the store, the end.
STALE = {
    "free": ("    val world = heap World(42)\n", "    p = world\n", "    free world\n"),
    "arena": ("    val a = Arena(4096)\n    val world = heap(in: a) World(42)\n", "    p = world\n",
              "    a.reset()\n"),
    "payload": ("    var sh: Shape = shape(42)\n", "    p = sh.cell()\n", "    sh = shape(3)\n"),
    "shared": ("    var s = shared Kept(World(42))\n", "    p = s.w\n", "    s = shared Kept(World(3))\n"),
}

F = "    val f = func() -> Int { return p.seed }\n"
# How the closure is held, and the expression or statement that runs it.
ROUTES = {
    "named": (F, "    println(\"{f()}\")\n"),
    "other name": (F + "    val g = f\n", "    println(\"{g()}\")\n"),
    "named later": (F, "    val g = f\n    println(\"{g()}\")\n"),
    "field": (F + "    val b = Case(f)\n", "    println(\"{b.f()}\")\n"),
    "field of a field": (F + "    val o = Outer(Case(f))\n", "    println(\"{o.b.f()}\")\n"),
    "object given": (F + "    val b = Case(f)\n", "    println(\"{open_box(b)}\")\n"),
    "method of its object": (F + "    val r = Runner(f)\n", "    println(\"{r.go()}\")\n"),
    "interface value": (F + "    val r: Goes = Runner(f)\n", "    println(\"{r.go()}\")\n"),
    "list": (F + "    val fs = [f]\n", "    println(\"{fs[0]()}\")\n"),
    "pushed": (F + "    var fs: [func() -> Int] = []\n    fs.push(f)\n",
               "    for g in fs { println(\"{g()}\") }\n"),
    "map": (F + "    var m: Map[String, func() -> Int] = Map()\n    m.put(\"a\", f)\n",
            "    val g = m.get(\"a\")\n    if g != null { println(\"{g()}\") }\n"),
    "enum": (F + "    val h = Held.Some(f)\n",
             "    match h {\n        Held.Some(g) -> println(\"{g()}\")\n        Held.None -> println(\"none\")\n    }\n"),
    "given": (F, "    println(\"{apply(f)}\")\n"),
    "given on": (F, "    println(\"{relay(f)}\")\n"),
    "returned": (F + "    val g = same(f)\n", "    println(\"{g()}\")\n"),
    "list method": ("    val f = func(x: Int) -> Int { return x + p.seed }\n",
                    "    val ys = [0].map(f)\n    println(\"{ys[0]}\")\n"),
    "closure of a closure": (F + "    val g = func() -> Int { return f() }\n", "    println(\"{g()}\")\n"),
    "closure in a closure": ("    val g = func() -> Int {\n        val h = func() -> Int { return p.seed }\n"
                             "        return h()\n    }\n", "    println(\"{g()}\")\n"),
    "lambda that calls it": (F, "    println(\"{apply(func() -> Int { return f() })}\")\n"),
    "var": ("    var g = func() -> Int { return 0 }\n    g = func() -> Int { return p.seed }\n",
            "    println(\"{g()}\")\n"),
    "one of two": ("    var g = func() -> Int { return 0 }\n"
                   "    if keep.seed == 1 { g = func() -> Int { return p.seed } }\n", "    println(\"{g()}\")\n"),
    "through a local": ("    val f = func() -> Int {\n        val q = p\n        return q.seed\n    }\n",
                        "    println(\"{f()}\")\n"),
    "read, then assigned": ("    val f = func() -> Int {\n        val n = p.seed\n        p = good\n"
                            "        return n\n    }\n", "    println(\"{f()}\")\n"),
    "assigned on one path": ("    val f = func() -> Int {\n        if keep.seed == 2 { p = good }\n"
                             "        return p.seed\n    }\n", "    println(\"{f()}\")\n"),
}

OBJ = "    val world = heap World(42)\n    val keep = heap World(1)\n    val good: *World = keep\n" \
      "    val bad: *World = world\n    var p: *World = keep\n"
END = "    free keep\n"


def main(body, decls=""):
    return HEAD + decls + "func main() {\n" + body + "}\n"


HUB = "object Hub {\n    var p: *World\n    var q: *World\n    init(p: *World) {\n        self.p = p\n        self.q = p\n    }\n}\n"
GUARD = "object Guard {\n    val f: func() -> Int\n    drop { println(\"drop {self.f()}\") }\n}\n"
KEEPER = "object Keeper {\n    var f: func() -> Int\n    init(f: func() -> Int) { self.f = f }\n    func set(g: func() -> Int) { self.f = g }\n    func go() -> Int { return self.f() }\n    func watch(a: *World, b: *World) {\n        var best = a\n        self.f = func() -> Int { return best.seed }\n        if b.seed > a.seed { best = b }\n    }\n}\n"
PAIR = "object Pair {\n    var a: *World\n    var b: *World\n    init(a: *World, b: *World) {\n        self.a = a\n        self.b = b\n    }\n    readonly func second() -> Int { return self.b.seed }\n}\nfunc pair(a: *World, b: *World) -> Pair { return Pair(a, b) }\n"
BOTH = "func both(a: func() -> Void, b: func() -> Int) -> Int {\n    a()\n    return b()\n}\nfunc other(a: func() -> Void, b: func() -> Int) -> Int {\n    val n = b()\n    a()\n    return n\n}\n"
BOOK = """object Book {
    var sh: Shape
    var p: ?*World
    var n: Int
    init(n: Int) {
        self.sh = shape(n)
        self.p = null
        self.n = n
    }
    func mark() { self.p = self.sh.cell() }
    func turn(n: Int) { self.sh = shape(n) }
    readonly func read() -> Int {
        val q = self.p
        if q != null { return q.seed }
        return 0
    }
    readonly func count() -> Int { return self.n }
}
"""
# name: (code or None when it is correct, what a correct run prints, the program)
OTHER = {
    # What a closure stores in the `var` is there after it ran.
    "stored by a closure": ("E0376", "", main(OBJ + F + "    val put = func() { p = bad }\n    put()\n    free world\n    println(\"{f()}\")\n" + END)),
    "stored by a closure, read here": ("E0376", "", main(OBJ + "    val put = func() { p = bad }\n    put()\n    free world\n    println(\"{p.seed}\")\n" + END)),
    "argument stored by a closure": ("E0376", "", main(OBJ + F + "    val put = func(q: *World) { p = q }\n    put(world)\n    free world\n    println(\"{f()}\")\n" + END)),
    "stored by a closure of a list": ("E0376", "", main(OBJ + F + "    val put = func() { p = bad }\n    val ps = [put]\n    for q in ps { q() }\n    free world\n    println(\"{f()}\")\n" + END)),
    "stored by a closure given on": ("E0376", "", main(OBJ + F + "    val put = func() { p = bad }\n    run(put)\n    free world\n    println(\"{f()}\")\n" + END, "func run(f: func() -> Void) { f() }\n")),
    "repaired by a closure": (None, "1", main(OBJ + F + "    val fix = func() { p = good }\n    p = world\n    free world\n    fix()\n    println(\"{f()}\")\n" + END)),
    "repaired by a closure, read here": (None, "1", main(OBJ + "    val fix = func() { p = good }\n    p = world\n    free world\n    fix()\n    println(\"{p.seed}\")\n" + END)),
    # A closure that assigns the `var` first reads nothing of what it held.
    "assigned first": (None, "1", main(OBJ + "    val f = func() -> Int {\n        p = good\n        return p.seed\n    }\n    p = world\n    free world\n    println(\"{f()}\")\n" + END)),
    "assigned first, in a list": (None, "1", main(OBJ + "    val fs = [func() -> Int {\n        p = good\n        return p.seed\n    }]\n    p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END)),
    "only assigned": (None, "3", main(OBJ + "    val f = func() -> Int {\n        p = good\n        return 3\n    }\n    p = world\n    free world\n    println(\"{f()}\")\n" + END)),
    # What the `var` held where the closure was written is not what it reads.
    "first object freed": (None, "42", main(OBJ + F + "    p = world\n    free keep\n    println(\"{f()}\")\n    free world\n")),
    "never called": (None, "", main(OBJ + F + "    p = world\n    free world\n" + END)),
    "named, kept and put back": (None, "1", main(OBJ + F + "    p = world\n    free world\n    val b = Case(f)\n    p = keep\n    println(\"{b.f()}\")\n" + END)),
    # A `val` is copied where the closure is written.
    "stale copy": ("E0376", "", main("    val world = heap World(42)\n    val q: *World = world\n    free world\n    val f = func() -> Int { return q.seed }\n    println(\"{f()}\")\n")),
    "copy of the first": (None, "1", main(OBJ + "    val q = p\n    val f = func() -> Int { return q.seed }\n    p = world\n    free world\n    println(\"{f()}\")\n" + END)),
    # A field of a captured object, and its neighbour.
    "field": ("E0376", "", main(OBJ + "    var h = Hub(keep)\n    val f = func() -> Int { return h.p.seed }\n    h.p = world\n    free world\n    println(\"{f()}\")\n" + END, HUB)),
    "field of a list of closures": ("E0376", "", main(OBJ + "    var h = Hub(keep)\n    val fs = [func() -> Int { return h.p.seed }]\n    h.p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, HUB)),
    "other field": (None, "1", main(OBJ + "    var h = Hub(keep)\n    val f = func() -> Int { return h.q.seed }\n    h.p = world\n    free world\n    println(\"{f()}\")\n" + END, HUB)),
    "other field, in a list": (None, "1", main(OBJ + "    var h = Hub(keep)\n    val fs = [func() -> Int { return h.q.seed }]\n    h.p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, HUB)),
    # Paths, loops, blocks and defers.
    "local of a block": ("E0376", "", main("    val keep = heap World(1)\n    var p: *World = keep\n" + F + "    if keep.seed == 1 {\n        val a = World(5)\n        p = a\n    }\n    println(\"{f()}\")\n" + END)),
    "on one path": ("E0376", "", main(OBJ + F + "    if keep.seed == 1 { p = world }\n    free world\n    println(\"{f()}\")\n" + END)),
    "on the other path": (None, "", main(OBJ + F + "    val c = keep.seed == 1\n    if c { p = world }\n    free world\n    if not c { println(\"{f()}\") }\n" + END)),
    "next round": ("E0376", "", main("    val keep = heap World(1)\n    var p: *World = keep\n" + F + "    for i in range(2) {\n        println(\"{f()}\")\n        val t = heap World(i)\n        p = t\n        free t\n    }\n" + END)),
    "same round": (None, "0 1", main("    val keep = heap World(1)\n    var p: *World = keep\n" + F + "    for i in range(2) {\n        val t = heap World(i)\n        p = t\n        println(\"{f()}\")\n        free t\n    }\n" + END)),
    "a variable of each round": (None, "1 1 1", main("    val keep = heap World(1)\n    var fs: [func() -> Int] = []\n    for i in range(3) {\n        var p: *World = keep\n        val t = heap World(i)\n        p = t\n        free t\n        for g in fs { println(\"{g()}\") }\n        p = keep\n        fs.push(func() -> Int { return p.seed })\n    }\n" + END)),
    "stale at the end of its round": ("E0376", "", main("    val keep = heap World(1)\n    var fs: [func() -> Int] = []\n    for i in range(3) {\n        for g in fs { println(\"{g()}\") }\n        var p: *World = keep\n        fs.push(func() -> Int { return p.seed })\n        val t = heap World(i)\n        p = t\n        free t\n    }\n" + END)),
    "deferred": ("E0376", "", main(OBJ + F + "    defer println(\"{f()}\")\n    p = world\n    free world\n")),
    "drop block": ("E0376", "", main("    val keep = heap World(1)\n    defer free keep\n    var p: *World = keep\n    val g = Guard(func() -> Int { return p.seed })\n    val a = World(5)\n    p = a\n", GUARD)),
    # The closure leaves the function.
    "returned, freed": ("E0376", "", main("    val f = mk()\n    println(\"{f()}\")\n", "func mk() -> func() -> Int {\n    val keep = heap World(1)\n    val world = heap World(2)\n    var p: *World = keep\n    val f = func() -> Int { return p.seed }\n    p = world\n    free world\n    return f\n}\n")),
    "returned, local": ("E0376", "", main("    val f = mk()\n    println(\"{f()}\")\n", "func mk() -> func() -> Int {\n    val keep = heap World(1)\n    var p: *World = keep\n    val f = func() -> Int { return p.seed }\n    val a = World(5)\n    p = a\n    return f\n}\n")),
    "returned, of a parameter": ("E0376", "", main("    val world = heap World(42)\n    val keep = heap World(1)\n    val f = mk(keep, world)\n    free world\n    println(\"{f()}\")\n" + END, "func mk(a: *World, b: *World) -> func() -> Int {\n    var p = a\n    val f = func() -> Int { return p.seed }\n    p = b\n    return f\n}\n")),
    "kept by the caller": ("E0376", "", main("    val keep = heap World(1)\n    var k = Keeper(func() -> Int { return 0 })\n    give(k, keep)\n    println(\"{k.go()}\")\n" + END, "object Keeper {\n    var f: func() -> Int\n    init(f: func() -> Int) { self.f = f }\n    func go() -> Int { return self.f() }\n}\nfunc give(var k: Keeper, w: *World) {\n    var p = w\n    k.f = func() -> Int { return p.seed }\n    val a = World(5)\n    p = a\n}\n")),
    # A closure left in a `var` parameter is the caller's when the function returns.
    "left by a method, local": ("E0376", "", main("    val keep = heap World(1)\n    var k = Keeper(func() -> Int { return 0 })\n    give(k, keep)\n    println(\"{k.go()}\")\n" + END, KEEPER + "func give(var k: Keeper, w: *World) {\n    val a = World(5)\n    var p: *World = a\n    k.set(func() -> Int { return p.seed })\n}\n")),
    "left by a method, local stored later": ("E0376", "", main("    val keep = heap World(1)\n    var k = Keeper(func() -> Int { return 0 })\n    give(k, keep)\n    println(\"{k.go()}\")\n" + END, KEEPER + "func give(var k: Keeper, w: *World) {\n    var p = w\n    k.set(func() -> Int { return p.seed })\n    val a = World(5)\n    p = a\n}\n")),
    "left in a list": ("E0376", "", main("    var fs: [func() -> Int] = []\n    give(fs)\n    for f in fs { println(\"{f()}\") }\n", "func give(var fs: [func() -> Int]) {\n    val a = World(5)\n    var p: *World = a\n    fs.push(func() -> Int { return p.seed })\n}\n")),
    "left, and put back": (None, "1", main("    val keep = heap World(1)\n    var k = Keeper(func() -> Int { return 0 })\n    give(k, keep)\n    println(\"{k.go()}\")\n" + END, KEEPER + "func give(var k: Keeper, w: *World) {\n    var p = w\n    k.f = func() -> Int { return p.seed }\n    val a = World(5)\n    p = a\n    p = w\n}\n")),
    "kept, then another parameter": (None, "2", main("    val a = heap World(1)\n    val b = heap World(2)\n    var k = Keeper(func() -> Int { return 0 })\n    k.watch(a, b)\n    println(\"{k.go()}\")\n    free a\n    free b\n", KEEPER)),
    # An object that came whole: from an `init`, from a call.
    "object of an init": ("E0376", "", main(OBJ + "    var x = Pair(keep, world)\n    val f = func() -> Int { return x.b.seed }\n    free world\n    println(\"{f()}\")\n" + END, PAIR)),
    "object of a call": ("E0376", "", main(OBJ + "    var x = pair(keep, world)\n    val fs = [func() -> Int { return x.b.seed }]\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    # Storing one of its fields says nothing of the others.
    "object of an init, other field stored": ("E0376", "", main(OBJ + "    var x = Pair(keep, world)\n    val f = func() -> Int { return x.b.seed }\n    x.a = keep\n    free world\n    println(\"{f()}\")\n" + END, PAIR)),
    "object of an init, other field stored after": ("E0376", "", main(OBJ + "    var x = Pair(keep, world)\n    val f = func() -> Int { return x.b.seed }\n    free world\n    x.a = keep\n    println(\"{f()}\")\n" + END, PAIR)),
    "object of a call, other field stored, in a list": ("E0376", "", main(OBJ + "    var x = pair(keep, world)\n    val fs = [func() -> Int { return x.b.seed }]\n    x.a = keep\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    "object of an init, copied, other field stored": ("E0376", "", main(OBJ + "    val y = Pair(keep, world)\n    var x = y\n    val fs = [func() -> Int { return x.b.seed }]\n    x.a = keep\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    "object of an init, other field stored, copied": ("E0376", "", main(OBJ + "    var y = Pair(keep, world)\n    y.a = keep\n    var x = y\n    val fs = [func() -> Int { return x.b.seed }]\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    "object of an init, read by a method": ("E0376", "", main(OBJ + "    var x = Pair(keep, world)\n    val f = func() -> Int { return x.second() }\n    x.a = keep\n    free world\n    println(\"{f()}\")\n" + END, PAIR)),
    "object of an init, this field stored": (None, "1", main(OBJ + "    var x = Pair(keep, world)\n    val f = func() -> Int { return x.b.seed }\n    x.b = keep\n    free world\n    println(\"{f()}\")\n" + END, PAIR)),
    "object of an init, this field stored, in a list": (None, "1", main(OBJ + "    var x = pair(keep, world)\n    val fs = [func() -> Int { return x.b.seed }]\n    free world\n    x.b = keep\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    "object of an init, replaced": (None, "1", main(OBJ + "    var x = Pair(keep, world)\n    val fs = [func() -> Int { return x.b.seed }]\n    x.a = keep\n    free world\n    x = Pair(keep, keep)\n    for f in fs { println(\"{f()}\") }\n" + END, PAIR)),
    "left in a parameter's field, and replaced": (None, "0", main("    val keep = heap World(1)\n    var k = Keeper(func() -> Int { return 0 })\n    give(k, keep)\n    println(\"{k.go()}\")\n" + END, KEEPER + "func zero() -> Int { return 0 }\nfunc give(var k: Keeper, w: *World) {\n    var p = w\n    k.f = func() -> Int { return p.seed }\n    val a = World(5)\n    p = a\n    k.f = zero\n}\n")),
    # A method of the object leaves a pointer in it, another ends it (#2278).
    "kept by a method": ("E0376", "", main("    var b = Book(2)\n    val f = func() -> Int { return b.read() }\n    b.mark()\n    b.turn(5)\n    println(\"{f()}\")\n", BOOK)),
    "kept by a method, given on": ("E0376", "", main("    var b = Book(2)\n    val f = func() -> Int { return b.read() }\n    b.mark()\n    b.turn(5)\n    println(\"{apply(f)}\")\n", BOOK)),
    "kept by a method, ended by a closure": ("E0376", "", main("    var b = Book(2)\n    val f = func() -> Int { return b.read() }\n    val t = func() { b.turn(5) }\n    b.mark()\n    t()\n    println(\"{f()}\")\n", BOOK)),
    "kept by a method, not read": (None, "2", main("    var b = Book(2)\n    val f = func() -> Int { return b.count() }\n    b.mark()\n    b.turn(5)\n    println(\"{f()}\")\n", BOOK)),
    "kept by a method, not read, in a list": (None, "2", main("    var b = Book(2)\n    val fs = [func() -> Int { return b.count() }]\n    b.mark()\n    b.turn(5)\n    println(\"{fs[0]()}\")\n", BOOK)),
    # One closure ends what the next one reads.
    "reset by the closure before": ("E0376", "", main("    val a = Arena(4096)\n    val t = heap(in: a) World(42)\n    var p: *World = t\n    val f = func() -> Int { return p.seed }\n    val z = func() { a.reset() }\n    println(\"{both(z, f)}\")\n", BOTH)),
    "reset by the closure after": (None, "42", main("    val a = Arena(4096)\n    val t = heap(in: a) World(42)\n    var p: *World = t\n    val f = func() -> Int { return p.seed }\n    val z = func() { a.reset() }\n    println(\"{other(z, f)}\")\n", BOTH)),
    # A closure that only calls another one.
    "repaired by a closure of a closure": (None, "1", main(OBJ + F + "    val fix = func() { p = good }\n    val step = func() { fix() }\n    p = world\n    free world\n    step()\n    println(\"{f()}\")\n" + END)),
    "assigned on both paths, in a list": (None, "1", main(OBJ + "    val one = keep.seed == 1\n    val fs = [func() -> Int {\n        if one { p = good } else { p = good }\n        return p.seed\n    }]\n    p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END)),
    "assigned where the closure goes on, in a list": (None, "1", main(OBJ + "    val one = keep.seed == 1\n    val fs = [func() -> Int {\n        if not one { return 5 } else { p = good }\n        return p.seed\n    }]\n    p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END)),
    "assigned where the closure returns, in a list": ("E0376", "", main(OBJ + "    val one = keep.seed == 1\n    val fs = [func() -> Int {\n        if not one {\n            p = good\n            return 5\n        }\n        return p.seed\n    }]\n    p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END)),
    "assigned on one path, in a list": ("E0376", "", main(OBJ + "    val one = keep.seed == 1\n    val fs = [func() -> Int {\n        if not one { p = good }\n        return p.seed\n    }]\n    p = world\n    free world\n    for f in fs { println(\"{f()}\") }\n" + END)),
    "drop block that calls nothing": (None, "7 bye", main("    val world = heap World(42)\n    var p: *World = world\n    val g = Quiet(func() -> Int { return p.seed }, 7)\n    println(\"{g.n}\")\n    free world\n", "object Quiet {\n    val f: func() -> Int\n    val n: Int\n    drop { println(\"bye\") }\n}\n")),
}


def programs():
    for s, (made, store, end) in STALE.items():
        for r, (hold, run) in ROUTES.items():
            start = made + "    val keep = heap World(1)\n    val good: *World = keep\n    var p: *World = keep\n" + hold
            tail = ""
            yield f"{s}: {r}", "E0376", "", main(start + store + end + run + END), r == "named" or s == "free"
            yield f"{s}: {r}, before", None, "42", main(start + store + run + end + tail + END), r == "named" or s == "free"
            yield f"{s}: {r}, put back", None, "1", main(start + store + end + "    p = keep\n" + run + END), r == "named" or s == "free"
    for name, (code, out, text) in OTHER.items():
        yield name, code, out, text, True


def main_():
    args = sys.argv[2:]
    ironc = os.path.abspath(sys.argv[1])
    jobs = int(args[args.index("--jobs") + 1]) if "--jobs" in args else 2
    k, n = map(int, args[args.index("--part") + 1].split("/")) if "--part" in args else (1, 1)
    todo = list(programs())[k - 1::n]
    bad = []
    with tempfile.TemporaryDirectory() as tmp:
        def one(item):
            i, (name, code, out, text, run) = item
            src = os.path.join(tmp, f"p{i}.iron")
            with open(src, "w") as f:
                f.write(text)
            said = []
            for mode in ("on", "strict"):
                r = subprocess.run([ironc, "check", f"--borrow-check={mode}", src], capture_output=True,
                                   text=True, timeout=120)
                codes = sorted(set(re.findall(r"error\[(E\d+)\]", r.stdout + r.stderr)))
                if codes != ([code] if code else []):
                    said.append(f"{name}: {mode} says {codes or 'nothing'}, not {code or 'nothing'}\n{r.stderr}")
            if run:
                exe = os.path.join(tmp, f"p{i}.bin")
                b = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", exe], cwd=tmp,
                                   capture_output=True, text=True, timeout=240)
                if b.returncode:
                    return said + [f"{name}: does not build\n{b.stderr}"]
                r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
                stopped = r.returncode != 0 and re.search("stale pointer|dangling stack pointer", r.stderr)
                if code and not stopped:
                    said.append(f"{name}: is refused, but runs: {r.stdout!r} {r.stderr!r}")
                if not code and (r.returncode or r.stdout.split() != out.split()):
                    said.append(f"{name}: prints {r.stdout!r} {r.stderr!r}, not {out!r}")
            return said
        with ThreadPoolExecutor(jobs) as pool:
            for said in pool.map(one, enumerate(todo)):
                bad += said
    for b in bad:
        print(b)
    built = sum(1 for t in todo if t[4])
    print(f"{len(todo)} programs, {built} of them run, {len(bad)} wrong")
    if not bad and todo:
        print("closure_shared_var OK")
    return 1 if bad else 0


sys.exit(main_())
