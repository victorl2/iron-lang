#!/usr/bin/env python3
"""The matrix of #3835, #3849, #3868, #3879, #3901, #3937, #3996, #4164 and #4203: what a turn of a parallel `for` writes is up to a
value that it reads: from a lock, an atomic, a channel, a global or an
object behind an interface.

    race   two turns can be at one write at once. E0380 in every mode, a
           build without the checker too.
    own    they cannot: accepted without the checker, run, and the writes
           are counted.

Usage: turn_state_matrix.py IRONC [--jobs N] [--no-run] [--only REGEX] [--emit DIR]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = """import atomic
import channel

object Page {
    var n: Int
    var id: Int
    init(id: Int) {
        self.n = 0
        self.id = id
    }
    func hit() { self.n += 1 }
}
object Safe {
    val m: Mutex[Int]
    val k: Int
    init(k: Int) {
        self.m = Mutex(0)
        self.k = k
    }
}
interface Loud { readonly func shout() }
object Horn impl Loud {
    val k: Int
    readonly func shout() { bump() }
}
object Calm impl Loud {
    val k: Int
    readonly func shout() {}
}
val page = shared Page(0)
val pages: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3),
                            shared Page(4), shared Page(5), shared Page(6), shared Page(7)]
val same = page
val PERM = [0, 1, 0, 1, 2, 3, 2, 3]
val OWN = [7, 6, 5, 4, 3, 2, 1, 0]
val M = Mutex(0)
val A = Mutex(0)
val B = Mutex(0)
val ROOM = RWLock(0)
val FREE = Mutex(1)
val TWO = Mutex(2)
val x = shared Safe(1)
val y = shared Safe(2)
val z = x
val safes: [shared Safe] = [shared Safe(0), shared Safe(1)]
val horn: Loud = Horn(1)
val calm: Loud = Calm(1)
var CUR = shared Mutex(0)
val COUNT = AtomicInt.new(0)
val FLAG = AtomicBool.new(false)
val WIDE: Channel[Int] = Channel[Int](100)
val ONE: Channel[Int] = Channel[Int](1)
func bump() { page.hit() }
func put(p: shared Page) { p.hit() }
func count(m: Mutex[Int]) -> Int {
    val g = m.lock()
    val n = g.get()
    g.set(n + 1)
    return n
}
func enter(m: Mutex[Int]) -> Bool {
    val g = m.lock()
    if g.get() > 0 {
        g.set(g.get() - 1)
        return true
    }
    return false
}
func leave(m: Mutex[Int]) {
    val g = m.lock()
    g.set(g.get() + 1)
}
func total() -> Int {
    var n = page.n
    for p in pages { n += p.n }
    return n
}
"""

# What ends, what is copied, and what returns a closure (#3868).
LAST = """object Last {
    val k: Int
    init(k: Int) { self.k = k }
    drop { put(pages[self.k]) }
}
"""
CP = """object Cp {
    val k: Int
    var c: Int
    init(k: Int) {
        self.k = k
        self.c = 0
    }
    copy { self.c += 1 }
}"""
ADDER = "func adder(k: Int) -> func(Int) -> Int { return func(x: Int) -> Int { return x + k } }"
COUNTER = """func counter(k: Int) -> func() -> Int {
    var n = k
    return func() -> Int {
        n += 1
        return n - 1
    }
}"""
FOUR = "var m: Map[Int, Int] = Map()\nfor k in range(4) { m.put(k * 8, %s) }\n"
FILL = "for k in range(100000) { FULL.send(0) }"
FULL = "val FULL: Channel[Int] = Channel[Int](1000000)"

# name -> (declarations, body of the turn, statements of `main` before the loop)
STEP = "%sobject Step {\n    val c: shared Page\n    val k: Int\n    init(c: shared Page, k: Int) {\n        self.c = c\n        self.k = k\n    }\n    drop { self.c.id = self.c.id * 2 + self.k }\n}"
SETS = "var MODE = 0\nobject Sets {\n    val k: Int\n    init(k: Int) { self.k = k }\n    %s { MODE = 1 }\n}"
ENDS = "object Ends {\n    val k: Int\n    init(k: Int) { self.k = k }\n    readonly func n() -> Int { return self.k }\n    drop { put(pages[self.k]) }\n}\nfunc see(d: Ends) -> Int { return d.k }"
# What a `put` into a map of the turn's own replaces (#3702).
FILLS = ENDS + """
func fill_one(var m: Map[Int, shared Ends], k: Int) { m.put(1, shared Ends(k)) }
func made_one(k: Int) -> Map[Int, shared Ends] {
    var m: Map[Int, shared Ends] = Map()
    m.put(1, shared Ends(k))
    return m
}
func fill_and(var m: Map[Int, shared Ends], k: Int, j: Int) -> shared Ends {
    m.put(1, shared Ends(k))
    return shared Ends(j)
}"""
MINE = "var m: Map[Int, shared Ends] = Map()\n"
KINDS = "interface Kind { readonly func id() -> Int }\n" + "\n".join("object K%d impl Kind {\n    val k: Int\n    readonly func id() -> Int { return self.k }\n    drop { put(pages[self.k]) }\n}" % n for n in (1, 2))
WHERE = "func where(v: View[Float], x: Float) -> Int {\n    val at = v.index_of(x)\n    if at == null { return 9 }\n    return at\n}"
ACC = """object Acc {
    var t: Int
    var c: Int
    init() {
        self.t = 0
        self.c = 0
    }
    func add(k: Int) { self.t = (self.t + k) % 1000 }
    func twice(k: Int) {
        self.add(k)
        self.add(k + 1)
    }
    func run() { for k in range(30011) { self.add(k) } }
    readonly func sum() -> Int { return self.t + self.c }
}
"""
TWO = """object Two {
    var a: Acc
    val b: shared Acc
    init() {
        self.a = Acc()
        self.b = shared Acc()
    }
    func go(k: Int) {
        self.a.add(k)
        self.b.add(self.a.t)
    }
}"""
# What `main` does before the loop, longer than what is followed step by step
# (#3901): declarations and statements, after which COUNT is 1.
LONG = {
    "a long `for`": ("", "var t = 0\nfor k in range(30000) { t = (t * 3 + k) % 1000 }\nif t >= 0 { COUNT.set(1) }"),
    "a long `while`": ("", "var t = 0\nvar k = 0\nwhile k < 30000 {\n    t = (t * 3 + k) % 1000\n    k += 1\n}\nif t >= 0 { COUNT.set(1) }"),
    "nested loops": ("", "var t = 0\nfor k in range(200) { for j in range(200) { t = (t + k * j) % 1000 } }\nif t >= 0 { COUNT.set(1) }"),
    "a long loop that calls": ("func mix(a: Int, b: Int) -> Int {\n    if a > b { return a - b }\n    return (a * 3 + b) % 1000\n}", "var t = 0\nfor k in range(30000) { t = mix(t, k) }\nif t >= 0 { COUNT.set(1) }"),
    "a long loop in a function": ("func work() -> Int {\n    var t = 0\n    for k in range(30000) { t = (t * 3 + k) % 1000 }\n    return t\n}", "if work() >= 0 { COUNT.set(1) }"),
    "a long loop over a global": ("var T = 0", "for k in range(30000) { T = (T * 3 + k) % 1000 }\nif T >= 0 { COUNT.set(1) }"),
    "a long loop that breaks": ("", "var t = 0\nfor k in range(30000) {\n    t += 1\n    if t == 25000 { break }\n}\nif t == 25000 { COUNT.set(1) }"),
    "a long loop over a list": ("var T = 0", "var xs: [Int] = []\nfor k in range(30000) { xs.push(k) }\nvar t = 0\nfor k in range(30000) { t += xs[k] }\nT = t\nCOUNT.set(1)"),
    "a long loop that writes from within a string": ("var T = 0\nfunc tick() -> Int {\n    T += 1\n    return T\n}", "for k in range(30000) { val s = \"{tick()}\" }\nif T == 30000 { COUNT.set(1) }"),
    "a long loop that writes from within an index": ("var T = 0\nval THREE = [1, 2, 3]\nfunc tick() -> Int {\n    T += 1\n    return T\n}", "for k in range(30000) { val s = THREE[tick() % 3] }\nif T == 30000 { COUNT.set(1) }"),
    "a loop of a hundred million": ("var T = 0", "var t = 0\nfor k in range(100000000) { t = (t * 3 + k) % 1000 }\nT = t\nCOUNT.set(1)"),
    # An object or a list that changes (#3937).
    "a long loop that calls a method": (ACC, 'var a = Acc()\nfor k in range(30011) { a.add(k) }\nif a.t == 55 { COUNT.set(1) }'),
    "a long loop that calls a method that calls one": (ACC, 'var a = Acc()\nfor k in range(30011) { a.twice(k) }\nif a.t == 121 { COUNT.set(1) }'),
    "a long loop that writes a field": (ACC, 'var a = Acc()\nfor k in range(30011) { a.c += 1 }\nif a.sum() == 30011 { COUNT.set(1) }'),
    "a long loop in a method": (ACC, 'var a = Acc()\na.run()\nif a.t == 55 { COUNT.set(1) }'),
    "a long `while` over a field": (ACC, 'var a = Acc()\nwhile a.c < 30011 {\n    a.add(a.c)\n    a.c += 1\n}\nif a.t == 55 { COUNT.set(1) }'),
    "a long loop over an object with two names": (ACC, 'val a = shared Acc()\nval b = a\nfor k in range(30011) {\n    a.add(k)\n    b.t += a.t % 7\n}\nif b.t == 105 { COUNT.set(1) }'),
    "a long loop over a global object": (ACC + "val G = shared Acc()", 'for k in range(30011) { G.add(k) }\nif G.t == 55 { COUNT.set(1) }'),
    "a long loop over a global value": (ACC + "var G = Acc()", 'for k in range(30011) { G.add(k) }\nif G.t == 55 { COUNT.set(1) }'),
    "a long loop over an object in an object": (ACC + TWO, 'var w = Two()\nfor k in range(30011) { w.go(k) }\nif w.b.t * 3 + w.a.t == 715 { COUNT.set(1) }'),
    "a long loop that lends an object to a `var`": (ACC + "func into(var a: Acc, k: Int) { a.t = (a.t + k * 2) % 1000 }", 'var a = Acc()\nfor k in range(30011) { into(a, k) }\nif a.t == 110 { COUNT.set(1) }'),
    "a long loop that lends a number to a `var`": ("func inc(var n: Int, k: Int) { n = (n + k) % 1000 }", 'var z = 0\nfor k in range(30011) { inc(z, k) }\nif z == 55 { COUNT.set(1) }'),
    "a long loop that gives a handle": (ACC + "func into(a: shared Acc, k: Int) { a.t = (a.t + k * 2) % 1000 }", 'val a = shared Acc()\nfor k in range(30011) { into(a, k) }\nif a.t == 110 { COUNT.set(1) }'),
    "a long loop that lends an object": (ACC + "func of(a: Acc, k: Int) -> Int { return (a.sum() + k) % 1000 }", 'var a = Acc()\nfor k in range(30011) { a.t = of(a, k) }\nif a.t == 55 { COUNT.set(1) }'),
    "a long loop beside a copy": (ACC, 'var a = Acc()\nval b = a\nfor k in range(30011) { a.t += b.t + 1 }\nif a.t + b.t == 30011 { COUNT.set(1) }'),
    "a long loop that reads a list": ("", 'val xs = [4, 5, 6]\nvar z = 0\nfor k in range(30011) { z = (z * 3 + xs[k % 3]) % 1000 }\nif z == 358 { COUNT.set(1) }'),
    "a long loop that writes a list": ("", 'var xs = [0, 0, 0]\nfor k in range(30011) { xs[k % 3] += k }\nif xs[1] == 150115022 { COUNT.set(1) }'),
    "a long list that is asked": ("", 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nvar t = 0\nfor x in xs { t += x }\nif t == 450315055 and xs[30010] == 30010 { COUNT.set(1) }'),
    "a long global list": ("var XS: [Int] = []", 'for k in range(30011) { XS.push(k) }\nvar t = 0\nfor k in range(XS.len()) { t += XS[k] }\nXS.push(7)\nif t == 450315055 and XS[30011] == 7 { COUNT.set(1) }'),
    # What a number picks, lists of a fixed length, long lists that change (#3996).
    "a long loop or list, picked": (ACC, 'var xs = [Acc(), Acc()]\nfor k in range(30011) { xs[k % 2].add(k) }\nif xs[0].t == 30 { COUNT.set(1) }'),
    "a long loop or list, picked shared": (ACC, 'var xs = [shared Acc(), shared Acc()]\nfor k in range(30011) { xs[k % 2].add(k) }\nif xs[0].t == 30 { COUNT.set(1) }'),
    "a long loop or list, picked same twice": (ACC, 'val a = shared Acc()\nvar xs = [a, a]\nfor k in range(30011) { xs[k % 2].add(k) }\nif xs[0].t * 1000 + a.t == 55055 { COUNT.set(1) }'),
    "a long loop or list, picked field": (ACC, 'var xs = [Acc(), Acc(), Acc()]\nfor k in range(30011) { xs[k % 3].t += k }\nif xs[1].t == 150115022 { COUNT.set(1) }'),
    "a long loop or list, picked global": (ACC + 'var XS = [Acc(), Acc()]', 'for k in range(30011) { XS[k % 2].add(k) }\nif XS[1].t == 25 { COUNT.set(1) }'),
    "a long loop or list, picked global shared": (ACC + 'var XS = [shared Acc(), shared Acc()]', 'for k in range(30011) { XS[k % 2].add(k) }\nif XS[1].t == 25 { COUNT.set(1) }'),
    "a long loop or list, handle name": (ACC, 'val xs = [shared Acc(), shared Acc()]\nfor k in range(30011) {\n    val a = xs[k % 2]\n    a.add(k)\n}\nif xs[1].t == 25 { COUNT.set(1) }'),
    "a long loop or list, copy name": (ACC, 'var xs = [Acc(), Acc()]\nfor k in range(30011) {\n    val a = xs[k % 2]\n    xs[k % 2].add(k)\n    xs[(k + 1) % 2].c += a.t\n}\nif xs[1].c == 7245040 { COUNT.set(1) }'),
    "a long loop or list, var copy name": (ACC, 'var xs = [Acc(), Acc()]\nfor k in range(30011) {\n    var a = xs[k % 2]\n    a.add(k)\n    xs[(k + 1) % 2].t = a.t\n}\nif xs[1].t == 55 { COUNT.set(1) }'),
    "a long loop or list, pick function": (ACC + 'val XS = [shared Acc(), shared Acc()]\nfunc pick(k: Int) -> shared Acc { return XS[k % 2] }', 'for k in range(30011) { pick(k).add(k) }\nif XS[1].t == 25 { COUNT.set(1) }'),
    "a long loop or list, round objects": (ACC, 'var xs = [Acc(), Acc()]\nfor k in range(9011) {\n    xs[k % 2].add(k)\n    for a in xs { xs[0].c += a.t }\n}\nif xs[0].c == 8506220 { COUNT.set(1) }'),
    "a long loop or list, round handles": (ACC, 'val xs = [shared Acc(), shared Acc()]\nfor k in range(9011) { for a in xs { a.add(k) } }\nif xs[0].t == 555 { COUNT.set(1) }'),
    "a long loop or list, round live": (ACC, 'var xs = [Acc(), Acc()]\nfor k in range(9011) { for a in xs {\n    xs[1].t += 1\n    xs[0].c = (xs[0].c * 3 + a.t) % 1009 } }\nif xs[0].c == 782 { COUNT.set(1) }'),
    "a long loop or list, var lend": (ACC + 'func into(var a: Acc, var n: Int, k: Int) {\n    a.add(k)\n    n += a.t }', 'var xs = [Acc(), Acc()]\nvar ns = [1, 2, 3]\nfor k in range(30011) { into(xs[k % 2], ns[k % 3], k) }\nif ns[1] + xs[0].t == 4722585 { COUNT.set(1) }'),
    "a long loop or list, grid": ('', 'var g = [[0, 0], [0, 0], [0, 0]]\nfor k in range(30011) { g[k % 3][k % 2] += k }\nif g[1][1] == 75050008 { COUNT.set(1) }'),
    "a long loop or list, grid len": ('', 'var g: [[Int]] = [[], []]\nfor k in range(30011) { g[k % 2].push(k) }\nif g[1].len() + g[0][7] == 15019 { COUNT.set(1) }'),
    "a long loop or list, list in object in list": ('object Q { var xs: [Int]\n    init() { self.xs = [0, 0] } }', 'var qs = [Q(), Q()]\nfor k in range(30011) { qs[k % 2].xs[k % 2] += k }\nif qs[1].xs[1] == 225150025 { COUNT.set(1) }'),
    "a long loop or list, many objects": (ACC, 'var xs: [Acc] = []\nfor k in range(200) { xs.push(Acc()) }\nfor k in range(30011) { xs[k % 200].add(k) }\nif xs[7].t == 57 { COUNT.set(1) }'),
    "a long loop or list, long rounds of objects": (ACC, 'var xs: [Acc] = []\nfor k in range(150) { xs.push(Acc()) }\nfor a in xs { for k in range(150) { xs[k].t += 1 } }\nif xs[149].t == 150 { COUNT.set(1) }'),
    "a long loop or list, pop": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval p = xs.pop()\nif xs.len() * 2 + p == 90030 { COUNT.set(1) }'),
    "a long loop or list, sort": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push((k * 7919) % 10007) }\nxs.sort()\nif xs[500] == 166 { COUNT.set(1) }'),
    "a long loop or list, reverse": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nxs.reverse()\nif xs[5] == 30005 { COUNT.set(1) }'),
    "a long loop or list, remove": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval p = xs.remove(3)\nif xs[5] * 10 + p == 63 { COUNT.set(1) }'),
    "a long loop or list, insert": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nxs.insert(3, 77)\nif xs[5] * 100 + xs[3] == 477 { COUNT.set(1) }'),
    "a long loop or list, sum": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nif xs.sum() == 450315055 { COUNT.set(1) }'),
    "a long loop or list, contains": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nvar z = 0\nif xs.contains(30010) { z += 1 }\nif xs.contains(30011) { z += 2 }\nif z == 1 { COUNT.set(1) }'),
    "a long loop or list, slice": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval ys = xs[100..20000]\nif ys[5] + ys.len() == 20005 { COUNT.set(1) }'),
    "a long loop or list, slice after write": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nxs[105] = 9\nval ys = xs[100..20000]\nif ys[5] == 9 { COUNT.set(1) }'),
    "a long loop or list, map": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { return x * 3 })\nif ys[500] == 1500 { COUNT.set(1) }'),
    "a long loop or list, map captured": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval q = xs[9]\nval ys = xs.map(func(x: Int) -> Int { return x * q })\nif ys[500] == 4500 { COUNT.set(1) }'),
    "a long loop or list, filter": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval ys = xs.filter(func(x: Int) -> Bool { return x % 3 == 1 })\nif ys[500] + ys.len() == 11505 { COUNT.set(1) }'),
    "a long loop or list, reduce": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval z = xs.reduce(1, func(a: Int, x: Int) -> Int { return (a * 3 + x) % 1009 })\nif z == 890 { COUNT.set(1) }'),
    "a long loop or list, filter map sum": ('func dbl(x: Int) -> Int { return x * 2 }', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nval z = xs.filter(func(x: Int) -> Bool { return x % 3 == 1 }).map(dbl).sum()\nif z == 300230044 { COUNT.set(1) }'),
    "a long loop or list, foreach": (ACC + 'val G = shared Acc()', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nxs.forEach(func(x: Int) { G.add(x) })\nif G.t == 55 { COUNT.set(1) }'),
    "a long loop or list, pop loop": ('', 'var xs: [Int] = []\nfor k in range(30011) { xs.push(k) }\nvar t = 0\nwhile xs.len() > 7 { t = (t * 3 + xs.pop()) % 1009 }\nif t + xs.len() == 503 { COUNT.set(1) }'),
    "a long loop or list, queue loop": ('', 'var xs = [1, 2, 3]\nfor k in range(30011) {\n    xs.insert(0, k)\n    val z = xs.remove(2)\n    xs[1] += z % 5\n}\nxs.sort()\nif xs[0] + xs[2] * 7 == 210094 { COUNT.set(1) }'),
    "a long loop or list, clear loop": ('', 'var xs: [Int] = []\nvar m = 0\nfor k in range(30011) {\n    xs.push(k)\n    if xs.len() == 100 {\n        m += xs.sum() % 7\n        xs.reverse()\n        m += xs[0] % 3\n        xs.clear()\n    }\n}\nif m * 100 + xs.len() == 119911 { COUNT.set(1) }'),
    "a long loop or list, fixed": ('', 'var xs: [Int; 3] = [0, 0, 0]\nfor k in range(30011) { xs[k % 3] += k }\nif xs[1] == 150115022 { COUNT.set(1) }'),
    "a long loop or list, fixed global": ('var F: [Int; 3] = [0, 0, 0]', 'for k in range(30011) { F[k % 3] += k }\nif F[1] == 150115022 { COUNT.set(1) }'),
    "a long loop or list, fixed copy": ('', 'var xs: [Int; 3] = [0, 0, 0]\nval ys = xs\nfor k in range(30011) { xs[k % 3] += k + ys[1] }\nif xs[1] + ys[1] == 150115022 { COUNT.set(1) }'),
    "a long loop or list, fixed in object": ('object W { var f: [Int; 3]\n    init() { self.f = [0, 0, 0] }\n    func go(k: Int) { self.f[k % 3] += k } }', 'var w = W()\nval o = w\nfor k in range(30011) { w.go(k) }\nif w.f[1] + o.f[1] == 150115022 { COUNT.set(1) }'),
    "a long loop or list, fixed objects": (ACC, 'var xs: [Acc; 2] = [Acc(), Acc()]\nfor k in range(30011) { xs[k % 2].add(k) }\nif xs[1].t == 25 { COUNT.set(1) }'),
    "a long loop or list, fixed bool": ('', 'var xs: [Bool; 3] = [false, false, false]\nfor k in range(30011) { xs[k % 3] = not xs[(k + 1) % 3] }\nvar z = 0\nif xs[0] { z += 1 }\nif xs[1] { z += 2 }\nif xs[2] { z += 4 }\nif z == 5 { COUNT.set(1) }'),
    "a long loop or list, fixed grid": ('', 'var g: [[Int; 2]; 2] = [[0, 0], [0, 0]]\nfor k in range(30011) { g[k % 2][(k / 2) % 2] += k }\nif g[1][1] == 112567510 { COUNT.set(1) }'),
    "a long loop or list, lent changes": (ACC + 'var G = Acc()\nfunc of(a: Acc, k: Int) -> Int {\n    G.t += 1\n    return a.t }', 'var s = 0\nfor k in range(30011) { s = of(G, k) }\nif s == 30010 { COUNT.set(1) }'),
    "a long loop or list, lent fixed changes": ('var F: [Int; 3] = [0, 0, 0]\nfunc of(a: [Int; 3], k: Int) -> Int {\n    F[1] += 1\n    return a[1] }', 'var s = 0\nfor k in range(30011) { s = of(F, k) }\nif s == 30010 { COUNT.set(1) }'),
    "a long loop or list, readonly changes": (ACC + 'var G = P()\nobject P { var a: Acc\n    val h: shared Acc\n    init() { self.a = Acc()\n        self.h = shared Acc() }\n    readonly func see() -> Int {\n        G.a.t += 1\n        G.h.t += 1\n        return self.a.t * 7 + self.h.t } }', 'var s = 0\nfor k in range(30011) { s = G.see() }\nif s == 240081 { COUNT.set(1) }'),
    "a long loop or list, lent element changes": (ACC + 'var XS = [Acc(), Acc()]\nfunc of(a: Acc, k: Int) -> Int {\n    XS[k % 2].t += 1\n    return a.t }', 'var s = 0\nfor k in range(30011) { s = (s * 3 + of(XS[k % 2], k)) % 1009 }\nif s == 456 { COUNT.set(1) }'),
    "a long loop or list, lent twice": (ACC + 'var G = Acc()\nfunc in2(a: Acc, k: Int) -> Int {\n    G.t += 1\n    return a.t }\nfunc of(a: Acc, k: Int) -> Int {\n    G.t += 1\n    return in2(a, k) + in2(G, k) }', 'var s = 0\nfor k in range(30011) { s = of(G, k) }\nif s == 180062 { COUNT.set(1) }'),
    "a long loop or list, list in global handle": ('object Q { var xs: [Int]\n    var f: [Int; 3]\n    init() { self.xs = [0, 0, 0]\n        self.f = [0, 0, 0] }\n    func go(k: Int) { self.xs[k % 3] += k\n        self.f[k % 3] += self.xs[1] % 5 } }\nval G = shared Q()', 'for k in range(30011) { G.go(k) }\nif G.xs[1] + G.f[2] == 150125025 { COUNT.set(1) }'),
    "a long loop or list, long list in global handle": ('object Q { var xs: [Int]\n    init() { self.xs = [] } }\nval G = shared Q()\nval H = G', 'for k in range(30011) { G.xs.push(k) }\nG.xs.reverse()\nval p = H.xs.pop()\nif G.xs[7] + H.xs[2] + p + H.xs.len() == 90021 { COUNT.set(1) }'),
    "a long loop or list, handles in a global list, lists in them": ('object Q { var xs: [Int]\n    init() { self.xs = [0, 0] } }\nval GQ = [shared Q(), shared Q()]', 'for k in range(30011) { GQ[k % 2].xs[k % 2] += k }\nif GQ[1].xs[1] == 225150025 { COUNT.set(1) }'),
    "a long loop or list, floats in list": ('', 'var fs: [Float] = []\nfor k in range(30011) { fs.push(1.5) }\nif fs.len() == 30011 { COUNT.set(1) }'),
    "a long loop or list, map other": ('var YS = [0, 0]', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int {\n    YS[x % 2] += x\n    return x + YS[1] })\nif ys[50] + YS[1] == 23175 { COUNT.set(1) }'),
    "a long loop or list, var param": ('func w(var a: Int) { for k in range(30011) { a = (a * 3 + k) % 1009 } }', 'var z = 4\nw(z)\nif z == 496 { COUNT.set(1) }'),
    "a long loop or list, var param element": ('func w(var a: Int) { for k in range(30011) { a = (a * 3 + k) % 1009 } }', 'var zs = [1, 4]\nw(zs[1])\nif zs[1] + zs[0] == 497 { COUNT.set(1) }'),
    "a long loop or list, var param field": (ACC + 'func w(var a: Int) { for k in range(30011) { a = (a * 3 + k) % 1009 } }', 'var q = Acc()\nw(q.c)\nif q.c == 685 { COUNT.set(1) }'),
    "a long loop or list, rows": ('', 'val g = [[1, 2], [3, 4, 5]]\nvar t = 0\nfor k in range(9011) { for r in g { t = (t * 3 + r[k % 2] + r.len()) % 1009 } }\nif t == 983 { COUNT.set(1) }'),
    "a long loop or list, copied": ('', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nvar ys = xs.copy()\nfor k in range(30011) { ys[k % 300] += k }\nys.sort()\nif ys[7] + xs[7] == 1486825 { COUNT.set(1) }'),
    "a long loop or list, copied by hand": ('', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nvar ys = xs.copy()\nfor k in range(30011) { ys[k % 300] += xs[k % 7] }\nif ys[7] + xs[7] == 319 { COUNT.set(1) }'),
    "a map of values that is cleared": (ENDS + "\nfunc wipe(p: shared Page) { p.n = 0 }", 'var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(0)) }\nh.clear()\nwipe(pages[0])\nif true { COUNT.set(1) }'),
    "a loop over a map": ("", 'var h: Map[Int, Int] = Map()\nfor k in range(5) { h.put(k, 0) }\nfor v in h.values() { page.id = v }\nif true { COUNT.set(1) }'),
}
# These write the list that is gone over, and what comes of that is not told: a
# number that was there before may not be believed (#3996).
NOT_TOLD = {
    "a long loop or list, map writes": ('', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int {\n    xs[50] = 5\n    return x })\nif ys[50] == 5 { COUNT.set(1) }'),
    "a long loop or list, reduce writes": ('', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nval z = xs.reduce(0, func(a: Int, x: Int) -> Int {\n    xs[50] = 5\n    return a + x })\nif z == 44805 { COUNT.set(1) }'),
    "a long loop or list, filter writes": ('', 'var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nval ys = xs.filter(func(x: Int) -> Bool {\n    xs[50] = 5\n    return x % 5 == 0 })\nif ys.len() == 60 { COUNT.set(1) }'),
    "a long loop or list, foreach writes": ('var XS: [Int] = []\nvar T = 0', 'for k in range(300) { XS.push(k) }\nXS.forEach(func(x: Int) {\n    T += x\n    XS.reverse() })\nif T == 44700 { COUNT.set(1) }'),
}
# Where values end (#3879): the races, each with %s for the element. With `i`
# there the turns keep apart.
MEET = {
    "drop of a list that is pushed to": (ENDS, "var ds = [Ends(%s)]\nds.push(Ends(%s))", 16),
    "drop of two values without a name": (ENDS, "val n = see(Ends(%s)) + see(Ends(%s))", 16),
    "put after a method of a value without a name": (ENDS, "val n = Ends(%s).n()\nput(pages[%s])", 16),
    "drop of a handle with two names": (ENDS, "val a = shared Ends(%s)\nval b = a", 8),
    "drop of a part of a tuple": (ENDS, "val t = (Ends(%s), 1)\nval (d, n) = t", 16),
    "drop of what a task returns": (ENDS, 'val h = spawn("t") { return Ends(%s) }\nval d = await h', 8),
    "drop of what a task returns to nobody": (ENDS, 'val h = spawn("t") { return Ends(%s) }', 8),
    "drop in a map entry": (ENDS, "var m: Map[Int, shared Ends] = Map()\nm.put(1, shared Ends(%s))", 8),
    "drop of what a second put replaces": (FILLS, MINE + "m.put(1, shared Ends(%s))\nm.put(1, shared Ends(i))", 16),
    "drop in a map entry beside one of another key": (FILLS, MINE + "m.put(2, shared Ends(%s))\nm.put(1, shared Ends(i))", 16),
    "drop of what a put replaces after a var parameter": (FILLS, MINE + "fill_one(m, %s)\nm.put(1, shared Ends(i))", 16),
    "drop of what a put replaces in the map of a call": (FILLS, "var m = made_one(%s)\nm.put(1, shared Ends(i))", 16),
    "drop of what a put in a loop replaces": (FILLS, MINE + "for k in range(2) { m.put(1, shared Ends(%s)) }", 16),
    "drop of what a put replaces after a closure": (FILLS, MINE + "val f = func() { m.put(1, shared Ends(%s)) }\nf()\nm.put(1, shared Ends(i))", 16),
    "drop of what a put replaces after its argument put": (FILLS, MINE + "m.put(1, fill_and(m, %s, i))", 16),
    "drop of what a put replaces after an assignment in an if": (FILLS, MINE + "if i >= 0 { m = made_one(%s) }\nm.put(1, shared Ends(i))", 16),
    "drop of what a put replaces in a taken map": (FILLS, MINE + "m.put(1, shared Ends(%s))\nvar o = m.take()\no.put(1, shared Ends(i))", 16),
    "drop in a map entry after a clear": (FILLS, MINE + "m.put(1, shared Ends(%s))\nm.clear()\nm.put(1, shared Ends(i))", 16),
    "put after a break over a map": ("", "var m: Map[Int, Int] = Map()\nfor k in range(4) { m.put(k + i * 8, k) }\nvar n = 0\nfor k in m.keys() {\n    n = k\n    break\n}\nif n < 99 { put(pages[%s]) }", 8),
    "put after a search in a map": ("", "var m: Map[Int, Int] = Map()\nfor k in range(5) { m.put(k, k) }\nvar n = 9\nfor k in m.keys() {\n    if k == 3 {\n        n = k\n        break\n    }\n}\nif n == 3 { put(pages[%s]) }", 8),
    "closure in a map": ("", "var m: Map[Int, func() -> Int] = Map()\nm.put(1, func() -> Int { return %s })\nval f = m.get(1)\nput(pages[f()])", 8),
    "closure in a list": ("", "val fs = [func() -> Int { return 0 }, func() -> Int { return %s }]\nput(pages[fs[1]()])", 8),
    "task with a channel of the turn": ("", 'val q: Channel[Int] = Channel[Int](1)\nval h = spawn("t") { q.send(%s) }\nawait h\nput(pages[q.recv()])', 8),
    # What was left by #3879 (#3901).
    "drop of the entries of a map": (ENDS, "var m: Map[Int, Ends] = Map()\nfor k in range(5) { m.put(k, Ends(%s)) }", 40),
    "put after the entries of a map end": (ENDS, "if true {\n    var m: Map[Int, Ends] = Map()\n    for k in range(3) { m.put(k, Ends(i)) }\n}\nput(pages[%s])", 32),
    "drop of the entries of a cleared map": (ENDS, "var m: Map[String, Ends] = Map()\nfor k in range(5) { m.put(\"{k}\", Ends(%s)) }\nm.clear()", 40),
    "drop of the lists in a map": (ENDS, "var m: Map[Int, [Ends]] = Map()\nfor k in range(3) { m.put(k, [Ends(%s), Ends(%s)]) }", 48),
    "put in a loop over a map of values": (ENDS, "var m: Map[Int, Ends] = Map()\nfor k in range(3) { m.put(k, Ends(i)) }\nfor (k, v) in m { put(pages[%s]) }", None),
    # An atomic, a lock or a channel beside values that end in any order (#3937).
    "put after an atomic after a cleared map": (ENDS, "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(i)) }\nh.clear()\nif COUNT.get() == 0 { put(pages[%s]) }", 48),
    "put after a lock after a cleared map": (ENDS, "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(i)) }\nh.clear()\nif M.lock().get() == 0 { put(pages[%s]) }", 48),
    "put after a channel after a cleared map": (ENDS, "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(i)) }\nh.clear()\nWIDE.send(1)\nif WIDE.recv() == 1 { put(pages[%s]) }", 48),
    "cleared map after an atomic": (ENDS, "val n = COUNT.get()\n" + "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(%s)) }\nh.clear()", 40),
    "cleared map after a count": (ENDS, "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(%s)) }\nif COUNT.add(1) > 0 { h.clear() }", 40),
    "cleared map after a count, and an element of its own": (ENDS, "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(%s)) }\nif COUNT.add(1) > 0 { h.clear() }\nput(pages[i])", 48),
    "put in a loop over a map after an atomic": (ENDS, "val n = COUNT.get()\n" + "var h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(i)) }\nfor (k, v) in h { put(pages[%s]) }", None),
    "put after an atomic after a loop over a map": ("", FOUR % "i" + "for k in m.keys() { put(pages[i]) }\nif COUNT.get() == 0 { put(pages[%s]) }", 40),
    "drop of a list of an interface": (KINDS, "val ks: [Kind] = [K1(%s), K2(%s), K1(%s)]", 24),
    "drop of a list of an interface, reversed": (KINDS, "var ks: [Kind] = [K1(%s), K2(%s)]\nks.reverse()", 16),
    "drop of a list of an interface, one removed": (KINDS, "var ks: [Kind] = [K1(%s), K1(%s), K2(%s)]\nks.remove(0)", 24),
    "drop of a long list": (ENDS, "var ds: [Ends] = []\nfor k in range(300) { ds.push(Ends(%s)) }", 2400),
    "drop of a copy of a value without a name": (ENDS, "val a = Ends(%s).copy()", None),
    "put after a copy of a value without a name": (ENDS, "val n = see(Ends(i).copy())\nput(pages[%s])", None),
    "index_of on a view": (WHERE, "val xs = [1.5, 2.5, 3.5]\nif where(xs, 2.5) == 1 { put(pages[%s]) }", 8),
    "index_of on a view, not there": (WHERE, "val xs = [0.1, 0.2]\nif where(xs, 0.3) == 9 { put(pages[%s]) }", 8),
}
LASTS = "object Lasts {\n    val k: Int\n    init(k: Int) { self.k = k }\n    drop { page.id = self.k + 100 }\n}"
FIRSTS = "object Lasts {\n    val k: Int\n    init(k: Int) { self.k = k }\n    drop {\n        if page.id == 0 and self.k == 0 { M.lock().set(1) }\n        page.id = 1\n    }\n}"
SEEN = "object Num {\n    var n: Int\n    init() { self.n = 0 }\n}\nobject Seen {\n    var seen: Map[Int, Int]\n    var v: Num\n    init() {\n        self.seen = Map()\n        self.v = Num()\n    }\n}\nval SEENS: [shared Seen] = [%s]" % ", ".join(["shared Seen()"] * 8)
SIX = "var m: Map[Int, Int] = Map()\nfor k in range(6) { m.put(k * 8 + 3, k) }\nval s = SEENS[i]\nfor v in m.values() {\n    "
LASTLY = "var h: Map[Int, Lasts] = Map()\nfor k in range(5) { h.put(k, Lasts(k)) }\n"
OUTER = STEP % "" + "\nobject Outer {\n    val c: shared Page\n    val k: Int\n    drop { %s }\n}"
RACES = {
    "drop of what a closure that runs twice replaces": (FILLS, MINE + "val f = func() { m.put(1, shared Ends(0)) }\nf()\nf()"),
    # What a lock holds, and a turn changes.
    "lock equal": ("", "if M.lock().get() == 0 { bump() }\nM.lock().set(1)"),
    "lock modulo": ("", "if M.lock().get() % 2 == 0 { bump() }\nM.lock().set(i)"),
    "lock asked, set, then used": ("", "val k = M.lock().get()\nM.lock().set(1)\nif k == 0 { bump() }"),
    "lock another turn sets": ("", "if M.lock().get() == 1 { bump() }\nM.lock().set(1)"),
    "read guard asked": ("", "if ROOM.read().get() == 0 { bump() }\nROOM.write().set(1)"),
    "count that starts again": ("", "val k = count(M)\nif k % 2 == 0 { bump() }"),
    "element by a count": ("", "put(pages[count(M) % 2])"),
    "two places": ("", "if enter(TWO) {\n    bump()\n    leave(TWO)\n}"),
    "place given back too early": ("", "if enter(FREE) {\n    leave(FREE)\n    bump()\n}"),
    "lock set before the loop": ("", "if M.lock().get() == 0 { bump() }\nM.lock().set(1)", "M.lock().set(0)"),
    "lock of a list of numbers": ("val WORK = Mutex([1, 1])", "if WORK.lock().get()[0] == 1 { bump() }\nWORK.lock().set([0, 0])"),
    # Which lock it is.
    "two handles": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = y.m.lock()\n    bump()\n}"),
    "elements of a list": ("", "val g = safes[i % 2].m.lock()\nbump()"),
    "a handle and a lock": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = A.lock()\n    bump()\n}"),
    "exchanged lock": ("", "var prev = CUR\nval own = shared Mutex(0)\nif true {\n    val g = A.lock()\n    prev = CUR\n    CUR = own\n}\nval h = prev.lock()\nbump()"),
    "own lock handed on": ("", "val own = shared Mutex(1)\nif true {\n    val g = A.lock()\n    CUR = own\n}\nif own.lock().get() == 1 { bump() }"),
    # Behind an interface.
    "interface, two locks": ("", "if i % 2 == 0 {\n    val g = A.lock()\n    horn.shout()\n} else {\n    val g = B.lock()\n    horn.shout()\n}"),
    "interface of the turn": ("", "val h: Loud = Horn(i)\nif i % 2 == 0 {\n    val g = A.lock()\n    h.shout()\n} else {\n    val g = B.lock()\n    h.shout()\n}"),
    "interface given": ("func go(h: Loud) { h.shout() }", "if M.lock().get() == 0 { go(horn) }\nM.lock().set(1)"),
    # What a global holds.
    "element by a flag": ("", "if page.id == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }"),
    "element by a flag that changes": ("", "if page.id == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }", "page.id = i0()"),
    "element by a list": ("", "put(pages[PERM[i]])"),
    "element by its number": ("", "for p in pages { if p.id == i % 2 { put(p) } }"),
    "second name": ("", "if i % 2 == 0 { put(page) } else { put(same) }"),
    # Atomics and channels.
    "after an atomic": ("", "val c = COUNT.add(1)\nput(pages[i % 2])"),
    "atomic asked": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }\nCOUNT.set(1)"),
    "atomic that main puts back": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }\nCOUNT.set(1)", "COUNT.set(0)"),
    "atomic beside an enum": ("enum State {\n    Idle,\n    Busy(Int)\n}\nval OTHER = Mutex(State.Idle)", "if COUNT.add(1) > 0 { put(pages[i % 2]) }"),
    "atomic claimed twice": ("", "if FLAG.compare_and_set(false, true) {\n    FLAG.set(false)\n    bump()\n}"),
    "after a channel": ("", "WIDE.send(1)\nput(pages[i % 2])"),
    "element by a channel": ("", "WIDE.send(0)\nval k = WIDE.recv()\nput(pages[k])"),
    # Later, or through a list, a map or a view.
    "deferred": ("func step(i: Int) {\n    defer put(pages[i % 2])\n}", "step(i)"),
    "deferred past its lock": ("func step(i: Int) {\n    defer bump()\n    if true { val g = A.lock() }\n}", "step(i)"),
    "insert": ("", "var xs: [shared Page] = [pages[i]]\nxs.insert(0, page)\nput(xs[0])"),
    "pop": ("", "var xs: [shared Page] = [pages[i], page, pages[i]]\nval q = xs.pop()\nval p = xs.pop()\nput(p)"),
    "sort": ("", "var xs = [9, i % 2]\nxs.sort()\nput(pages[xs[0]])"),
    "reverse": ("", "var xs = [i, 9, i % 2]\nxs.reverse()\nput(pages[xs[0]])"),
    "map of names": ("", 'var m: Map[String, Int] = Map()\nm.put("a", i % 2)\nm.put("b", i)\nval v = m.get("a")\nif v != null { put(pages[v]) }'),
    "view": ("func step(v: View[shared Page], i: Int) { put(v[i % 2]) }", "step(pages.view(), i)"),
    # Through a slice, a view, the stages of a list, a table, a type test or a
    # `try` (#3849).
    "slice": ("", "val two = pages[0..2]\nput(two[i % 2])"),
    "slice to the end": ("", "val rest = pages[6..]\nput(rest[i % 2])"),
    "slice of a slice": ("", "put(pages[1..7][2..4][i % 2])"),
    "slice declared": ("val FEW = pages[0..2]", "put(FEW[i % 2])"),
    "slice of a view": ("", "put(pages.view().slice(0, 2)[i % 2])"),
    "slice of a view given": ("func step(v: View[shared Page], i: Int) { put(v.slice(1, 3)[i % 2]) }", "step(pages.view().slice(2, 6), i)"),
    "loop over a view": ("", "for p in pages.view() { put(p) }"),
    "loop over a part of a view": ("", "for p in pages.view().slice(i % 4, 5) { put(p) }"),
    "number of a view": ("", "var ks = [0, 0, 0]\nks.view_mut().slice(1, 3).fill(i % 2)\nput(pages[ks[2]])"),
    "loop over a view, by a lock": ("", "for p in pages.view() { if M.lock().get() == 0 { put(p) } }\nM.lock().set(1)"),
    "forEach": ("", "val ks = [i % 2]\nks.forEach(func(k: Int) { put(pages[k]) })"),
    "forEach of a global": ("", "pages.forEach(func(p: shared Page) { put(p) })"),
    "forEach of a function": ("", "pages.forEach(put)"),
    "forEach after a lock": ("", "val ks = [i % 2]\nks.forEach(func(k: Int) {\n    if true { val g = A.lock() }\n    put(pages[k])\n})"),
    "map of a list": ("", "val ks = [i, i + 2].map(func(k: Int) -> Int { return k % 2 })\nput(pages[ks[1]])"),
    "filter": ("", "val ks = [i + 5, i % 2].filter(func(k: Int) -> Bool { return k < 2 })\nput(pages[ks[0]])"),
    "filter of handles": ("", "pages.filter(func(p: shared Page) -> Bool { return p.id < 2 }).forEach(func(p: shared Page) { put(p) })"),
    "reduce": ("", "put(pages[[i, 1 - i].reduce(0, func(a: Int, k: Int) -> Int { return a + k })])"),
    "sum and contains": ("", "if [i, 9].contains(9) { put(pages[[i, 1 - i].sum()]) }"),
    "taken out of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nm.put(2, i % 2)\nm.remove(1)\nput(pages[m.get(2)])"),
    "taken as a whole": ("", "var xs = [i % 2]\nval ys = xs.take()\nvar m: Map[Int, Int] = Map()\nm.put(1, ys[xs.len()])\nval n = m.take()\nput(pages[n.get(1)])"),
    "found in a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nif not m.has(2) and m.len() == 1 { put(pages[m.get_or(2, i % 2)]) }"),
    "keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i % 2, i)\nfor k in m.keys() { put(pages[k]) }"),
    "entries": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nfor (k, v) in m { put(pages[v]) }"),
    "set": ("", "var s: Set[Int] = Set()\ns.add(1)\nif not s.add(1) {\n    for k in s { put(pages[k]) }\n}"),
    "type test": ("", "if horn is Horn { put(pages[i % 2]) }"),
    "type test, a field of it": ("", "if horn is Horn { put(pages[(i % 2) * horn.k]) }"),
    "type test of the turn": ("", "val h: Loud = Horn(i)\nif not (h is Calm) { put(pages[i % 2]) }"),
    "match on an interface": ("", "match calm {\n    Horn(h) -> { put(pages[i]) }\n    Calm(c) -> { put(pages[(i % 2) * c.k]) }\n}"),
    "match on a changed interface": ("var LOUD: Loud = Horn(1)", "match LOUD {\n    Horn -> { put(pages[i % 2]) }\n    Calm -> { put(pages[i / 2]) }\n}", "LOUD = Calm(2)"),
    "number of a string": ("", 'put(pages["abc"[1..3].len() - 2 + i % 2])'),
    "beside a heap object": ("", "val p = heap Page(0)\nput(pages[i % 2])\nfree p"),
    "try": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Ok(i % 2) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[k])\n    return Result.Ok(k)\n}", "val r = step(i)"),
    "try that returns": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Err(Bad.No) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    defer put(pages[i % 2])\n    return Result.Ok(try odd(i))\n}", "val r = step(i)"),
    # A table of several entries, in any order (#3868).
    "two keys": ("", "var m: Map[Int, Int] = Map()\nm.put(0, i)\nm.put(1, i)\nfor k in m.keys() { put(pages[k]) }"),
    "two entries": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nm.put(i + 9, 1)\nfor (k, v) in m { put(pages[v]) }"),
    "four entries": ("", FOUR % "k + i % 2" + "for (k, v) in m { put(pages[v]) }"),
    "four values": ("", FOUR % "k + i % 2" + "m.values().forEach(func(v: Int) { put(pages[v]) })"),
    "four keys in order": ("", FOUR % "0" + "m.put(i % 2, 0)\nvar ks = m.keys()\nks.sort()\nput(pages[ks[1] % 8])"),
    "the sum of four": ("", FOUR % "i % 2" + "var t = 0\nfor v in m.values() { t += v }\nput(pages[i % 2])\nif m.values().sum() < 0 { put(pages[t]) }"),
    "set of three": ("", "var s: Set[Int] = Set()\ns.add(i % 2)\ns.add(3)\ns.add(4)\nfor k in s { put(pages[k]) }"),
    "either of two keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nm.put(i + 9, i % 2)\nput(pages[m.get(m.keys()[0])])"),
    # A key, or a string, that is computed.
    "computed key": ("", 'var m: Map[String, Int] = Map()\nm.put("k{i}", i % 2)\nput(pages[m.get("k{i}")])'),
    "joined key": ("", 'var m: Map[String, Int] = Map()\nm.put("k" + i.to_string(), i % 2)\nput(pages[m.get_or("k{i}", i)])'),
    "`Bool` key": ("", "var m: Map[Bool, Int] = Map()\nm.put(i > 90, i)\nm.put(true, i % 2)\nput(pages[m.get(i < 90)])"),
    "bytes of a string": ("", 'for b in "ab".bytes() { put(pages[Int(b) - 97]) }'),
    "digit of a string": ("", 'val s = "{i % 2}"\nput(pages[Int(s.bytes()[0]) - 48])'),
    "length of a string": ("", 'put(pages["{i % 2 * 10}".len()])'),
    "strings that are equal": ("", 'if "a{i % 2}" == "a1" { put(pages[0]) }'),
    # A closure that a function returned.
    "returned closure": (ADDER, "val f = adder(i % 2)\nput(pages[f(0)])"),
    "returned closure, called there": (ADDER, "put(pages[adder(i % 2)(0)])"),
    "returned closure that counts": (COUNTER, "val f = counter(i % 2)\nval k = f()\nput(pages[f() - 1])"),
    "returned closure of a closure": (ADDER + "\nfunc twice(f: func(Int) -> Int) -> func(Int) -> Int { return func(x: Int) -> Int { return f(f(x)) } }", "val f = twice(adder(i % 2))\nput(pages[f(0)])"),
    # A list that its loop changes.
    "stage that changes its list": ("", "var xs = [i % 2, 0]\nxs.forEach(func(k: Int) {\n    xs[1] = k\n    put(pages[k])\n})"),
    "loop that changes its list": ("", "var xs = [i % 2, 0]\nfor k in xs {\n    xs[1] = 7\n    put(pages[k])\n}"),
    # A task.
    "task": ("", 'val h = spawn("t") { put(pages[i % 2]) }\nawait h'),
    "task that nothing waits for": ("func hit(k: Int) { put(pages[k]) }", 'spawn("t") { hit(i % 2) }'),
    "result of a task": ("", 'val h = spawn("t") { return i % 2 }\nput(pages[await h])'),
    "`var` that a task sets": ("", 'var k = i\nval h = spawn("t") { k = i % 2 }\nawait h\nput(pages[k])'),
    "after a task": ("", 'val h = spawn("t") { val k = i }\nawait h\nput(pages[i % 2])'),
    "loop in the loop": ("func hit(k: Int) { put(pages[k]) }", "for k in range(2) parallel { hit(k) }"),
    # The end of a value.
    "end of a value": (LAST, "val d = Last(i % 2)"),
    "end in a function": (LAST + "func step(i: Int) {\n    val d = Last(i % 2)\n    if i > 3 { return }\n    val e = Last(i)\n}", "step(i)"),
    "end of a value that was returned": (LAST + "func make(i: Int) -> Last {\n    val d = Last(i % 2)\n    return d\n}", "val d = make(i)"),
    "end of a value with no name": (LAST, "Last(i % 2)"),
    "end of a value that is replaced": (LAST, "var d = Last(i % 2)\nd = Last(i)"),
    "end of a field": (LAST + "object Two {\n    val a: Last\n    val b: Last\n    init(i: Int) {\n        self.a = Last(i % 2)\n        self.b = Last(i)\n    }\n}", "val d = Two(i)"),
    "end of a handle": (LAST, "val d = shared Last(i % 2)"),
    "end past its lock": (LAST, "val d = Last(i % 2)\nval g = A.lock()"),
    "after the end of a value": (LAST, "if true { val d = Last(i) }\nput(pages[i % 2])"),
    "end behind an interface": (LAST.replace("object Last {", "object Last impl Loud {\n    readonly func shout() {}"), "val d: Loud = Last(i % 2)"),
    # A `copy` block changes one field.
    "beside what `copy` changes": (CP, "val ds = [Cp(i % 2)].map(func(x: Cp) -> Cp { return x })\nput(pages[ds[0].k])"),
    "copied with a `copy` block": (CP, "val a = Cp(i % 2)\nval b = a\nput(pages[b.k])"),
    # What `main` did before the loop.
    "atomic that main sets": ("", "if COUNT.get() == 1 { put(pages[i % 2]) }", "COUNT.set(1)"),
    "lock that main sets": ("", "if M.lock().get() == 1 { put(pages[i % 2]) }", "if true { M.lock().set(1) }"),
    "channel that main fills": ("", "put(pages[WIDE.recv()])", "for k in range(90) { WIDE.send(0) }"),
    "channel that main fills for long": (FULL, "put(pages[FULL.recv()])", FILL),
    "list that main fills": ("var IDX: [Int] = []", "put(pages[IDX[i]])", "for k in range(8) { IDX.push(k % 2) }"),
    "objects that main makes": ("var NEW: [shared Page] = []\nvar AT: [Int] = []", "put(NEW[AT[i]])", "for k in range(8) {\n    NEW.push(shared Page(k))\n    AT.push(k / 2)\n}"),
    "one object twice": ("var NEW: [shared Page] = []", "put(NEW[i])", "for k in range(4) {\n    val p = shared Page(k)\n    NEW.push(p)\n    NEW.push(p)\n}"),
    "map that main fills": ("var AT: Map[Int, Int] = Map()", "put(pages[AT.get_or(i, i)])", "for k in range(8) { AT.put(k, k % 2) }"),
    "through a local of main": ("", "put(pages[i % 2])", "val h = pages[0]\nCOUNT.set(h.id)"),
    "set by a function": ("func setup(k: Int) {\n    COUNT.set(k)\n    page.id = 5\n}", "if COUNT.get() == 3 and page.id == 5 { put(pages[i % 2]) }", "setup(3)"),
    "set by a task": ("", "if COUNT.get() == 1 { put(pages[i % 2]) }", 'val h = spawn("t") { COUNT.set(1) }\nawait h'),
    # A loop whose rounds are all alike.
    "condition in a long loop": ("", "for r in range(100000) { if page.n < 9 { put(pages[i % 2]) } }"),
    "after a long loop": ("", "for r in range(100000) { val k = r0() }\nput(pages[i % 2])".replace("r0()", "i0()")),
    # The second answer brings a question of its own.
    # A value that is moved ends where it went, one with no name in its header.
    "end of a value that was taken": (STEP % "nocopy ", "val c = shared Page(0)\nif true {\n    val a = Step(c, i % 2)\n    if true { val b = a.take() }\n    put(pages[c.id])\n}"),
    "end in a condition": (STEP % "", "val c = shared Page(0)\nif Step(c, i % 2).k < 9 { put(pages[c.id]) }"),
    "end of a value of main": (SETS % "drop", "if MODE == 1 { put(pages[i % 2]) }", "if true { val d = Sets(1) }"),
    "two questions": ("", "if page.n < 9 { put(pages[i]) } elif page.id < 9 { put(pages[i % 2 + 4]) } else { put(pages[i]) }\nput(pages[i % 2])"),
}

# ... and the count of the writes.
OWN = {
    "first by a lock": ("", "var mine = false\nif true {\n    val g = M.lock()\n    if g.get() == 0 {\n        g.set(1)\n        mine = true\n    }\n}\nif mine { bump() }", 1),
    "count": ("", "if count(M) == 0 { bump() }", 1),
    "last by a count": ("", "if count(M) == 7 { bump() }", 1),
    "count that ends before it starts again": ("", "if count(M) % 64 == 0 { bump() }", 1),
    "element by a count": ("", "put(pages[count(M)])", 8),
    "one place": ("", "if enter(FREE) {\n    bump()\n    leave(FREE)\n}", None),
    "one place, waited for": ("", "while not enter(FREE) {}\nbump()\nleave(FREE)", 8),
    "two places, two pages": ("", "if enter(FREE) { put(pages[0]) } elif enter(FREE) { put(pages[1]) }", 1),
    "one lock by two names": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = z.m.lock()\n    bump()\n}", 8),
    "one lock by a name of the turn": ("", "val s = if_even(i)\nval g = s.m.lock()\nbump()", 8, "func if_even(i: Int) -> shared Safe {\n    if i % 2 == 0 { return x }\n    return z\n}"),
    "one element of a list": ("", "val g = safes[i % 1].m.lock()\nbump()", 8),
    "a page for each lock": ("", "val g = safes[i % 2].m.lock()\nput(pages[i % 2])", 8),
    "own lock handed on and closed": ("", "val own = shared Mutex(1)\nif true {\n    val g = A.lock()\n    CUR.lock().set(0)\n    CUR = own\n}\nval h = own.lock()\nif h.get() == 1 { bump() }", None),
    "interface, one lock": ("", "val g = A.lock()\nhorn.shout()", 8),
    "interface that writes nothing": ("", "if i % 2 == 0 {\n    val g = A.lock()\n    calm.shout()\n} else {\n    val g = B.lock()\n    calm.shout()\n}", 0),
    "element by a list": ("", "put(pages[OWN[i]])", 8),
    "element by its number": ("", "for p in pages { if p.id == i { put(p) } }", 8),
    "element by a flag, both its own": ("", "if page.id == i % 2 { put(pages[i]) } else { put(pages[7 - (7 - i)]) }", 8),
    "handed from turn to turn": ("", "while M.lock().get() != i {}\nbump()\nM.lock().set(i + 1)", 8),
    "first by an atomic": ("", "if COUNT.add(1) == 1 { bump() }", 1),
    "element by an atomic": ("", "put(pages[COUNT.add(1) - 1])", 8),
    "claimed": ("", "if FLAG.compare_and_set(false, true) { bump() }", 1),
    "claimed and let go": ("", "while not FLAG.compare_and_set(false, true) {}\nbump()\nFLAG.set(false)", 8),
    "channel of one": ("", "ONE.send(1)\nbump()\nval k = ONE.recv()", 8),
    "element by a channel": ("", "WIDE.send(i)\nput(pages[WIDE.recv()])", 8),
    "deferred under the lock": ("func step(i: Int) {\n    val g = A.lock()\n    defer bump()\n}", "step(i)", 8),
    "deferred, its own": ("func step(i: Int) {\n    defer put(pages[i])\n}", "step(i)", 8),
    "insert": ("", "var xs: [shared Page] = [page]\nxs.insert(0, pages[i])\nput(xs[0])", 8),
    "pop": ("", "var xs: [shared Page] = [page, pages[i]]\nval p = xs.pop()\nput(p)", 8),
    "sort": ("", "var xs = [9, i]\nxs.sort()\nput(pages[xs[0]])", 8),
    "map of names": ("", 'var m: Map[String, Int] = Map()\nm.put("a", i % 2)\nm.put("b", i)\nval v = m.get("b")\nif v != null { put(pages[v]) }', 8),
    "view": ("func step(v: View[shared Page], i: Int) { put(v[i]) }", "step(pages.view(), i)", 8),
    "free places that main sets": ("val LATER = Mutex(0)", "if enter(LATER) {\n    bump()\n    leave(LATER)\n}", None, "", "LATER.lock().set(1)"),

    # As in RACES, each with what is its own (#3849).
    "slice": ("", "val rest = pages[0..8]\nput(rest[i])", 8),
    "slice of a slice": ("", "put(pages[i..][0..1][0])", 8),
    "slice declared": ("val FEW = pages[0..4]", "if i < 4 { put(FEW[i]) } else { put(pages[4..8][i - 4]) }", 8),
    "slice is a copy": ("", "var xs = [i, 0]\nval ys = xs[0..2]\nxs[0] = i % 2\nput(pages[ys[0]])", 8),
    "slice of a view": ("", "put(pages.view().slice(i, i + 1)[0])", 8),
    "loop over a part of a view": ("", "for p in pages.view().slice(i, i + 1) { put(p) }", 8),
    "written through a view": ("", "var ks = [0, 0, 0]\nks.view_mut().slice(1, 3)[1] = i\nput(pages[ks[2]])", 8),
    "copied through a view": ("", "var ks = [i, 0, 0]\nks.view_mut().slice(1, 3).copy_from(ks.view().slice(0, 1))\nput(pages[ks[1]])", 8),
    "loop over a view under a lock": ("", "for p in pages.view() {\n    val g = A.lock()\n    put(p)\n}", 64),
    "forEach": ("", "val ks = [i]\nks.forEach(func(k: Int) { put(pages[k]) })", 8),
    "forEach under a lock": ("", "pages.forEach(func(p: shared Page) {\n    val g = A.lock()\n    put(p)\n})", 64),
    "forEach, by an atomic": ("", "[1].forEach(func(k: Int) { if COUNT.add(k) == 1 { bump() } })", 1),
    "map and filter": ("", "val ks = [i + 1, i + 90].map(func(k: Int) -> Int { return k - 1 }).filter(func(k: Int) -> Bool { return k < 8 })\nput(pages[ks[0]])", 8),
    "filter of handles": ("", "pages.filter(func(p: shared Page) -> Bool { return p.id == i }).forEach(put)", 8),
    "forEach that changes what it reads": ("object Ctr {\n    var c: Int\n    init(c: Int) { self.c = c }\n}", "var cs = [Ctr(0)]\ncs.forEach(func(c: Ctr) {\n    cs[0].c = 1\n    if c.c == 0 { put(pages[i]) } else { put(pages[i % 2]) }\n})", 8),
    "taken out of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i % 2)\nval gone = m.remove(1)\nif gone and not m.has(1) { put(pages[m.get_or(1, i)]) }", 8),
    "map that is a copy": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nval n = m.copy()\nm.remove(1)\nm.put(1, i % 2)\nput(pages[n.get(1)])", 8),
    "map changed in a call": ("func fill_up(var m: Map[Int, Int], i: Int) {\n    m.remove(1)\n    m.put(2, i)\n}", "var m: Map[Int, Int] = Map()\nm.put(1, 0)\nfill_up(m, i)\nif m.has(1) { put(pages[0]) }\nput(pages[m.get(2)])", 8),
    "taken as a whole": ("", "var xs = [i]\nval ys = xs.take()\nxs.push(i % 2)\nvar m: Map[Int, Int] = Map()\nm.put(1, ys[0])\nval n = m.take()\nm.put(1, 0)\nif m.len() == 1 and xs.len() == 1 { put(pages[n.get(1)]) } else { put(pages[0]) }", 8),
    "map asked in a call": ("func ask(m: Map[Int, Int]) { val f = m.find(5) }", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nask(m)\nif m.len() == 1 { put(pages[i]) } else { put(pages[0]) }", 8),
    "taken out of a copy of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nvar c = m.copy()\nc.remove(1)\nif c.find(1) == null { put(pages[i]) } else { put(pages[0]) }", 8),
    "view of a part of `self` that is replaced": ("object In {\n    var fx: [Int; 2]\n    init(n: Int) { self.fx = [n, n] }\n}\nobject Out {\n    var a: In\n    init(n: Int) { self.a = In(n) }\n    func go(v: View[Int], i: Int) -> Int {\n        self.a.fx = [i, i]\n        return v[0]\n    }\n}\nfunc sum(v: View[Int], o: shared Out, i: Int) -> Int {\n    var t = 0\n    for z in v {\n        o.a = In(i)\n        t = z\n    }\n    return t\n}\nfunc now(o: shared Out, i: Int) -> Int {\n    o.a.fx = [i, i]\n    return 1\n}", "val o = shared Out(0)\nput(pages[o.go(o.a.fx.view().slice(0, 1), i)])\nput(pages[sum(o.a.fx.view().slice(0, 2), o, i)])\nput(pages[o.a.fx.view()[now(o, i)]])", 24),
    "vector": ("", "var v: [Int; <= 4] = [0]\nv.push(i)\nval w = v.view().slice(1, 2)\nput(pages[w[0]])\nput(pages[v.view().slice(0, 2)[1]])\nv.forEach(func(k: Int) { if k == i and k > 0 { put(pages[k]) } })", 23),
    "view of an array that is replaced": ("object Row {\n    var fx: [Int; 2]\n    init(n: Int) { self.fx = [n, 1] }\n}\nobject Rows {\n    var r: Row\n    init(n: Int) { self.r = Row(n) }\n}\nfunc first(v: View[Int], r: shared Row, i: Int) -> Int {\n    r.fx = [i, i]\n    return v[0]\n}\nfunc second(v: View[Int], r: shared Rows, i: Int) -> Int {\n    r.r = Row(i)\n    return v[0]\n}", "val r = shared Row(0)\nval q = shared Rows(0)\nput(pages[first(r.fx.view().slice(0, 1), r, i)])\nput(pages[first(r.fx.view(), r, i)])\nput(pages[second(q.r.fx.view(), q, i)])\nput(pages[second(q.r.fx.view().slice(0, 1), q, i)])", 32),
    "keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nfor k in m.keys() { put(pages[k]) }", 8),
    "first of two keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, 0)\nm.put(i + 100, 0)\nfor k in m.keys() { if k < 8 { put(pages[k]) } }", 8),
    "set": ("", "var s: Set[Int] = Set()\ns.add(i)\ns.remove(i % 2 + 50)\nfor k in s { put(pages[k]) }", 8),
    "type test that fails": ("", "if horn is Calm { put(pages[i % 2]) }\nput(pages[i])", 8),
    "type that is never there": ("object Mute impl Loud {\n    val k: Int\n    readonly func shout() {}\n}\nvar LOUD: Loud = Horn(1)", "if LOUD is Mute { put(pages[i % 2]) } else { put(pages[i]) }", 8, "", "LOUD = Calm(2)"),
    "match on an interface": ("", "match horn {\n    Horn(h) -> { put(pages[i * h.k]) }\n    Calm -> { put(pages[i % 2]) }\n}", 8),
    "match on an interface that is replaced": ("", "var h: Loud = Horn(i)\nmatch h {\n    Horn(a) -> {\n        put(pages[a.k])\n        h = Calm(0)\n    }\n    Calm -> { put(pages[0]) }\n}\nif h is Horn { put(pages[0]) }", 8),
    "number of a string": ("", 'put(pages["abcdefgh"[0..i].len()])', 8),
    "number in a heap object": ("", "var p = heap Page(i)\np.id = i % 2\np.id = i\nput(pages[p.id])\nfree p", 8),
    "try": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] {\n    if i > 90 { return Result.Err(Bad.No) }\n    return Result.Ok(i)\n}\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[k])\n    return Result.Ok(k)\n}", "val r = step(i)", 8),
    "try that returns": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Err(Bad.No) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[i % 2])\n    return Result.Ok(k)\n}", "val r = step(i)", 0),
    "try under a lock": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] {\n    if i % 2 == 0 { return Result.Err(Bad.No) }\n    return Result.Ok(i)\n}\nfunc step(i: Int) -> Result[Int, Bad] {\n    val g = A.lock()\n    defer bump()\n    return Result.Ok(try odd(i))\n}", "val r = step(i)\nval h = A.lock()\nbump()", 16),

    # What a declaration says is read out of its turn, so all that it reads
    # must be the same at any time.
    "count by an initializer": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nval FIRST = next(C)\nval SECOND = next(C)", "if SECOND == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "read after a change": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nfunc go(i: Int, k: Int) { if k == 0 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    C.c = 3\n    val k = C.c\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "read by a method after a change": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nfunc go(i: Int, k: Int) { if k == 0 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    C.c = 3\n    val k = C.get()\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "length after a change": ("func go(i: Int, k: Int) { if k == 2 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    val xs: shared [Int] = shared [1, 2]\n    xs.push(3)\n    val k = xs.len()\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "object that was replaced": ("object Two {\n    var p: shared Page\n    init() { self.p = shared Page(0) }\n}\nval H = shared Two()\nval OLD = H.p\nval NOW: [shared Two] = [H]\nval WAS: [shared Page] = [OLD]\nfunc pick(i: Int) -> shared Page {\n    if i == 0 { return WAS[i] }\n    if i == 1 { return NOW[i - 1].p }\n    return pages[i]\n}", "put(pick(i))", 6, "", "H.p = shared Page(0)"),
    # A guard may go elsewhere, and then what its lock holds changes there.
    "number taken through a guard": ("func claim(g: MutexGuard[Int]) -> Int {\n    val n = g.get()\n    g.set(n + 1)\n    return n\n}", "var n = 0\nif true {\n    val g = M.lock()\n    n = claim(g)\n}\nput(pages[n])", 8),
    "number taken through a `var` guard": ("", "var n = 0\nif true {\n    var g = M.lock()\n    n = g.get()\n    g.set(n + 1)\n}\nput(pages[n])", 8),
    "atomic by two names": ("val TWIN = COUNT", "TWIN.set(1)\nif COUNT.get() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "atomic by a map": ("var BY: Map[Int, AtomicInt] = Map()", "BY.get(1).set(1)\nif COUNT.get() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8, "", "BY.put(1, COUNT)"),
    "atomic that main sets": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }", 0, "", "COUNT.set(1)"),
    # The parameter is what was given, though the caller's value changes.
    "interface given while it changes": ("interface Cell {\n    func inc()\n    readonly func value() -> Int\n}\nobject CA impl Cell {\n    var v: Int\n    init(v: Int) { self.v = v }\n    func inc() { self.v += 1 }\n    readonly func value() -> Int { return self.v }\n}\nfunc both(var a: Cell, b: Cell) -> Int {\n    a.inc()\n    return b.value()\n}", "var h: Cell = CA(1)\nif both(h, h) == 2 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "pointer": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}", "var v = Ctr()\nval p: *Ctr = v\nv.c = 5\nif p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "length by a function after a change": ("func go(i: Int, k: Int) { if k == 2 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    val xs: shared [Int] = shared [1, 2]\n    xs.push(3)\n    val k = len(xs)\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "pointer in an object": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n}\nobject Hp { val p: *Ctr }", "var v = Ctr()\nval h = Hp(v)\nv.c = 5\nif h.p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "pointer to what is replaced": ("object Ctr {\n    var c: Int\n    init(c: Int) { self.c = c }\n}", "var v = Ctr(0)\nval p: *Ctr = v\nv = Ctr(5)\nif p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "only one, replaced in a call": ("nocopy object One { val c: Int }\nfunc both(n: One, var m: One) -> Int {\n    m = One(9)\n    return n.c\n}", "var n = One(1)\nif both(n, n) == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    # As in RACES, each with what is its own (#3868).
    "two keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i)\nm.put(i + 90, i)\nfor k in m.keys() { if k < 8 { put(pages[k]) } }", 8),
    "four entries": ("", FOUR % "k * 90 + i" + "for (k, v) in m { if v < 8 { put(pages[v]) } }", 8),
    "one of two that is last": ("", "var m: Map[Int, Int] = Map()\nm.put(i, 0)\nm.put(i + 8, 0)\nvar last = 0\nfor k in m.keys() { last = k }\nput(pages[last % 8])", 8),
    "one of four that is last": ("", FOUR % "k" + "m.put(i + 40, 0)\nvar last = i\nfor k in m.keys() { if k >= 40 { last = k - 40 } }\nput(pages[last])", 8),
    "first of four": ("", FOUR % "k" + "var seen = false\nfor k in m.keys() {\n    if not seen { put(pages[i]) }\n    seen = true\n}", 8),
    "order of a copy": ("", "var m: Map[Int, Int] = Map()\nm.put(i, 0)\nm.put(i + 8, 0)\nval a = m.keys()\nval b = m.keys()\nif a[0] != b[0] { put(pages[0]) }\nput(pages[a[0] % 8])", 8),
    "sum of four": ("", FOUR % "0" + "m.put(1, i)\nvar t = 0\nfor v in m.values() { t += v }\nput(pages[t])", 8),
    "four, stopped early": ("", FOUR % "k" + "var n = 0\nfor k in m.keys() {\n    n += 1\n    if n == 2 { break }\n}\nput(pages[(n - 2) + i])", 8),
    "a count beside four": ("", FOUR % "k" + "val c = shared Page(0)\nfor k in m.keys() {\n    if c.n == 1 { put(pages[i]) }\n    c.hit()\n}", 8),
    "computed key": ("", 'var m: Map[String, Int] = Map()\nm.put("k{i}", i)\nm.put("k{i + 90}", 0)\nput(pages[m.get("k{i}")])', 8),
    "`Bool` key": ("", "var m: Map[Bool, Int] = Map()\nm.put(true, i)\nm.put(false, 0)\nput(pages[m.get(i < 90)])", 8),
    "bytes of a string": ("", 'val s = "{i}"\nfor b in s.bytes() { put(pages[Int(b) - 48]) }', 8),
    "length of a string that is not ASCII": ("", 'put(pages["\u00e9".bytes().len() - 2 + i])', 8),
    "strings that differ": ("", 'if "a{i}" == "a{i + 1}" { put(pages[0]) }\nput(pages[i])', 8),
    "returned closure": (ADDER, "val f = adder(i)\nval g = adder(1)\nput(pages[f(g(0) - 1)])", 8),
    "returned closure that counts": (COUNTER, "val f = counter(i)\nval g = counter(0)\nval k = g() + g()\nput(pages[f()])\nif f() == i { put(pages[0]) }", 8),
    "closures of a loop": (ADDER, "var fs: [func(Int) -> Int] = []\nfor k in range(3) { fs.push(adder(k)) }\nput(pages[fs[2](i) - 2])", 8),
    "closure of a value that changes": ("", "var k = 0\nval f = func() -> Int { return k }\nk = i\nput(pages[f()])", 8),
    "stage that changes its list": ("", "var xs = [i, i]\nxs.forEach(func(k: Int) {\n    xs[1] = 90\n    if k < 8 { put(pages[k]) }\n})", None),
    "task": ("", 'val h = spawn("t") { put(pages[i]) }\nawait h', 8),
    "task under a lock": ("", 'val h = spawn("t") {\n    val g = A.lock()\n    bump()\n}\nawait h', 8),
    "task that is waited for under a lock": ("", 'val g = A.lock()\nval h = spawn("t") { bump() }\nawait h', 8),
    "result of a task": ("", 'val h = spawn("t") { return i }\nval k = spawn("u") { return 0 }\nput(pages[await h + await k])', 8),
    "loop in the loop": ("func hit(k: Int) { put(pages[k]) }", "if i == 3 { for k in range(8) parallel { hit(k) } }", 8),
    "end of a value": (LAST, "val d = Last(i)", 8),
    "end under a lock": (LAST, "val g = A.lock()\nval d = Last(i % 2)", 8),
    "ends one after the other": ("object Step {\n    val c: shared Page\n    val k: Int\n    drop { self.c.id = self.c.id * 2 + self.k }\n}", "val c = shared Page(0)\nif true {\n    val a = Step(c, i)\n    val b = Step(c, 0)\n}\nput(pages[c.id])", 8),
    "end of a value that was handed on": (LAST + "func make(i: Int) -> Last {\n    val d = Last(i)\n    return d\n}", "val d = make(i)", 8),
    "handle that is still there": (LAST + "object Box2 { val h: shared Last }", "var keep: [shared Last] = []\nif true {\n    val d = shared Last(i)\n    keep.push(d)\n}\nif i > 90 { keep.clear() }", 8),
    "end that a lock orders": (LAST, "val g = A.lock()\nif true { val d = Last(0) }", 8),
    "end of a value that was taken": (STEP % "nocopy ", "val c = shared Page(0)\nif true {\n    val a = Step(c, i)\n    if true { val b = a.take() }\n    c.id = c.id * 2\n}\nput(pages[c.id / 2])", 8),
    "end of a value that was returned by `take`": (STEP % "nocopy " + "\nfunc make(c: shared Page, i: Int) -> Step {\n    val a = Step(c, i)\n    c.id = 1\n    return a.take()\n}", "val c = shared Page(0)\nif true { val d = make(c, i) }\nput(pages[c.id - 2])", 8),
    "end in a condition": (STEP % "", "val c = shared Page(0)\nif Step(c, i).k < 9 { put(pages[c.id]) }", 8),
    "end in a `while`": (STEP % "", "val c = shared Page(0)\nvar n = 0\nwhile Step(c, i).k >= n * 90 {\n    n += 1\n    if n == 1 { put(pages[c.id]) }\n    if n > 1 { break }\n}", 8),
    "end in a declaration": (STEP % "", "val c = shared Page(0)\nval k = Step(c, i).k\nput(pages[c.id])", 8),
    "end within a result": (STEP % "" + "\nfunc last(c: shared Page, i: Int) -> Int { return Step(c, i).k * 0 + c.id }", "val c = shared Page(0)\nput(pages[last(c, i)])", 8),
    "end of what a task returned": ("object Tick {\n    val k: Int\n    drop { COUNT.add(1) }\n}", 'val h = spawn("t") { return Tick(i) }\nval k = (await h).k\nif COUNT.get() == 0 { put(pages[i % 2]) }\nput(pages[k])', 8),
    "end within a `drop` block": (STEP % "" + "\nobject Outer {\n    val c: shared Page\n    val k: Int\n    drop { val s = Step(self.c, self.k) }\n}", "val c = shared Page(0)\nif true { val o = Outer(c, i) }\nput(pages[c.id + i - i])", 8),
    "copy of an object in an object": ("object In {\n    var k: Int\n    init(k: Int) { self.k = k }\n    copy { COUNT.add(1) }\n}\nobject Out {\n    var a: In\n    init(k: Int) { self.a = In(k) }\n}\nval GO: Out = Out(2)", "val b = GO\nif COUNT.get() == 0 { put(pages[i % 2]) }\nput(pages[i])", 8),
    "end of a value of main": (SETS % "drop", "put(pages[i * MODE])", 8, "", "if true { val d = Sets(1) }"),
    "value that main replaces": (SETS % "drop", "put(pages[i * MODE])", 8, "", "var d = Sets(1)\nd = Sets(2)"),
    "value that main copies": (SETS % "copy", "put(pages[i * MODE])", 8, "", "val d = Sets(1)\nval e = d\nMODE = MODE * e.k"),
    "what `copy` changes": (CP, "val a = Cp(i % 2)\nval b = a\nif b.c == 0 { put(pages[b.k]) } else { put(pages[i]) }", 8),
    "`copy` that changes another field": ("object Cq {\n    var k: Int\n    var c: Cr\n    init(k: Int) {\n        self.k = k\n        self.c = Cr(0)\n    }\n    copy { self.c.n += 1 }\n}\nobject Cr {\n    var n: Int\n    init(n: Int) { self.n = n }\n}", "val a = Cq(i)\nval b = a\nif b.c.n == 0 { put(pages[0]) } else { put(pages[b.k]) }", 8),
    "list that main fills": ("var IDX: [Int] = [0, 0]", "put(pages[IDX[i]])", 8, "", "IDX.clear()\nfor k in range(8) { IDX.push(7 - k) }"),
    "channel that main fills": ("", "put(pages[WIDE.recv()])", 8, "", "for k in range(8) { WIDE.send(k) }"),
    "channel that main empties": ("", "put(pages[WIDE.recv()])", 8, "", "WIDE.send(0)\nWIDE.send(0)\nval a = WIDE.recv() + WIDE.recv()\nfor k in range(8) { WIDE.send(k) }"),
    "objects that main makes": ("var NEW: [shared Page] = [page, page]", "put(NEW[i])\nput(pages[i])", 8, "", "NEW.clear()\nfor k in range(8) { NEW.push(shared Page(k)) }"),
    "object that main replaces": ("var NEW: [shared Page] = [page, page]", "if i < 2 { put(NEW[i]) }", 2, "", "NEW[1] = pages[1]"),
    "map that main fills": ("var AT: Map[Int, Int] = Map()", "put(pages[AT.get_or(i, 0)])", 8, "", "for k in range(9) { AT.put(k, k) }\nval gone = AT.remove(8)"),
    "set by a function": ("var MODE = 0\nfunc setup() { MODE = 1 }", "put(pages[i * MODE])", 8, "", "setup()"),
    "set by an initializer": ("func setup() -> Int {\n    COUNT.set(1)\n    return 1\n}\nval DONE = setup()", "if COUNT.get() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8, "", "M.lock().set(0)"),
    "first by an atomic that main sets": ("", "if COUNT.add(1) == 6 { bump() }", 1, "", "COUNT.set(5)"),
    "long loop": ("", "for r in range(100000) { if page.id == 1 { put(pages[i % 2]) } }\nput(pages[i])", 8),
    "two questions": ("", "var at = page.id + 1\nif page.id == 5 { at = 0 }\nif not (at < 0) { put(pages[i * at % 8]) }", 8, "", "page.id = i0()"),
    "copy block of a map": ("object Cp {\n    var c: Int\n    init(c: Int) { self.c = c }\n    copy { self.c += 100 }\n}", "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nif m.get(1).c == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "drop block with a value of its own": (OUTER % "val s = Step(self.c, self.k)", "val c = shared Page(0)\nif true { val o = Outer(c, i) }\nput(pages[c.id])", 8),
    "drop block with a list of its own": (OUTER % "val s = [Step(self.c, self.k)]", "val c = shared Page(0)\nif true { val o = Outer(c, i) }\nput(pages[c.id])", 8),
    "drop block with a value without a name": (OUTER % "Step(self.c, self.k)", "val c = shared Page(0)\nif true { val o = Outer(c, i) }\nput(pages[c.id])", 8),
    # What the rounds of a loop without an order tell each other (#3937).
    "map of values cleared by one turn": (ENDS, "if COUNT.add(1) == 1 {\n    var h: Map[Int, Ends] = Map()\n    for k in range(5) { h.put(k, Ends(0)) }\n}", 5),
    "map of values that ends under a lock": (ENDS, "val g = A.lock()\nval n = COUNT.get()\nvar h: Map[Int, Ends] = Map()\nfor k in range(5) { h.put(k, Ends(k % 2)) }\nh.clear()", 40),
    "last of a map under a lock": (LASTS, LASTLY + "val g = A.lock()\nh.clear()\nif page.id == 104 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "first of a map under a lock": (FIRSTS, "val n = COUNT.get()\n" + LASTLY + "val g = A.lock()\npage.id = 0\nh.clear()\nif M.lock().get() == 1 { put(pages[i % 2]) } else { put(pages[i]) }", None),
    # (the key 0 is not the first one of these six, and the pass begins with it)
    "map that the rounds fill, its length": (SEEN, SIX + "if v == 0 and s.seen.len() == 0 { put(pages[i % 2]) } else { put(pages[i]) }\n    s.seen.put(9, 1)\n}", 48),
    "map that the rounds fill, its copy": (SEEN, SIX + "if v == 0 and s.seen.copy().len() == 0 { put(pages[i % 2]) } else { put(pages[i]) }\n    s.seen.put(9, 1)\n}", 48),
    "map that the turn fills, its copy": (SEEN, "val s = SEENS[i]\ns.seen.put(9, 1)\nif s.seen.copy().len() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "map that the rounds fill, a key": (SEEN, SIX + "if v == 0 and not s.seen.has(9) { put(pages[i % 2]) } else { put(pages[i]) }\n    s.seen.put(9, 1)\n}", 48),
    "map that the rounds fill, its values": (SEEN, SIX + "var n = 0\n    for x in s.seen.values() { n += x }\n    if v == 0 and n == 0 { put(pages[i % 2]) } else { put(pages[i]) }\n    s.seen.put(9, 1)\n}", 48),
    "map that the ends fill": (SEEN + "\nobject Fills {\n    val s: shared Seen\n    val k: Int\n    val i: Int\n    drop {\n        if self.k == 0 and self.s.seen.len() == 0 { put(pages[self.i % 2]) } else { put(pages[self.i]) }\n        self.s.seen.put(9, 1)\n    }\n}", "var h: Map[Int, Fills] = Map()\nfor k in range(6) { h.put(k * 8 + 3, Fills(SEENS[i], k, i)) }\nh.clear()", 48),
    "copy of an object that the rounds change": (SEEN, "val was = SEENS[i].v.n\n" + SIX + "val c = s.v\n    if v == 0 and c.n == was { put(pages[i % 2]) } else { put(pages[i]) }\n    s.v.n = 1\n}", 48),
    "copy of an object that the rounds change, after an atomic": (SEEN, "val was = SEENS[i].v.n + COUNT.get()\n" + SIX + "val c = s.v\n    if v == 0 and c.n == was { put(pages[i % 2]) } else { put(pages[i]) }\n    s.v.n = 1\n}", 48),
    "atomic that the ends count": ("object Tick {\n    val k: Int\n    init(k: Int) { self.k = k }\n    drop { COUNT.add(1) }\n}", "var h: Map[Int, Tick] = Map()\nfor k in range(5) { h.put(k, Tick(k)) }\nh.clear()\nif COUNT.get() < 5 { put(pages[i % 2]) }\nput(pages[i])", 8),
    "drop block behind a function": (OUTER % "val s = Step(self.c, self.k)" + "\nfunc go(c: shared Page, i: Int) { val o = Outer(c, i) }", "val c = shared Page(0)\ngo(c, i)\nput(pages[c.id])", 8),
}
# With the body written in the loop. The checked modes report `d` there
# (E0379), a build without the checker does not, and must still look further.
HELD = "object Log {\n    var n: Int\n    init() { self.n = 1 }\n}\nobject Held {\n    val c: shared Log\n    val k: Int\n    init(c: shared Log, k: Int) {\n        self.c = c\n        self.k = k\n    }\n}\nobject Maybe {\n    var n: Int\n    var o: Held?\n    init() {\n        self.n = 0\n        self.o = null\n    }\n}\nobject Loudly impl Loud {\n    val c: shared Log\n    val k: Int\n    readonly func shout() {}\n}\nfunc other(i: Int) { put(pages[%s]) }"
INLINE = "val c = shared Log()\nval d = Held(c, 1)\nother(i)"
RACES["beside a value that only the checked modes report"] = (HELD % "i % 2", INLINE, "", True)
OWN["beside a value that only the checked modes report"] = (HELD % "i", INLINE, 8, "", "", True)
for name, (decls, body, count) in MEET.items():
    RACES[name] = (decls, body.replace("%s", "i % 2"))
    OWN[name] = (decls, body.replace("%s", "i"), count)
for name, (decls, before) in NOT_TOLD.items():
    OWN["after " + name] = (decls, "if COUNT.get() == 1 { put(pages[i]) } else { put(pages[i % 2]) }", 8, "", before)
for name, (decls, before) in LONG.items():
    RACES["after " + name] = (decls, "if COUNT.get() == 1 { put(pages[i % 2]) }", before)
    OWN["after " + name] = (decls, "if COUNT.get() == 1 { put(pages[i]) } else { put(pages[i % 2]) }", 8, "", before)


def indent(text, n):
    return "\n".join(" " * n + line if line else line for line in text.split("\n"))


# A lock that no turn leaves with what it is asked for (#4164): the turn that asks
# cannot tell, and what it writes for that answer is held against nothing.
TICK = """var T = 0
func tick() { T += 1 }
func first() -> Bool {
    val g = A.lock()
    if g.get() == 0 {
        g.set(1)
        return true
    }
    return false
}"""
NEVER = {
    "a claim of a lock that each turn set to taken": "A.lock().set(1)\nif i % 2 == 0 { if first() { tick() } } else { tick() }",
    "the same after a write under another lock": "if true {\n    val g = ROOM.write()\n    tick()\n}\nA.lock().set(1)\nif first() { tick() }",
    "as many rounds as a lock holds that each turn set to none": "B.lock().set(0)\nif i % 2 == 0 { for k in range(B.lock().get()) { tick() } } else { tick() }",
    "a question of a lock that each turn set": "B.lock().set(2)\nif i % 2 == 0 { if B.lock().get() == 3 { tick() } } else { tick() }",
}
for name, body in NEVER.items():
    # (one turn of the two kinds: the others do not write)
    OWN[name] = (TICK, body.replace("else { tick() }", "elif i == 1 { tick() }"), None)
    RACES[name + ", and a write beside it"] = (TICK, body + "\ntick()")
# The element that the message names is one where turns do meet.
RACES["an element chosen by what a lock holds"] = ("val NONE = Mutex(0)\nfunc take(m: Mutex[Int]) -> Int {\n    val g = m.lock()\n    if g.get() > 0 {\n"
    "        g.set(g.get() - 1)\n        return 1\n    }\n    return 0\n}", "val at = take(NONE)\nput(pages[(at / 1) % 3])",
    "for i in range(3) parallel { if i / 2 > 0 { val v = ONE.recv() } }")   # (main is not followed past this)
SAYS = {"an element chosen by what a lock holds": "both write `pages[0].n`"}

# What is calculated of constants has one value, also where it is not told which (#4203).
CUT = "val s = \"abcdefgh\".substring(0, 3)\n"
CONSTANT = {
    "the length of a part of a text": (CUT, "s.len() == 3"),
    "the length of a part of a text, held against another": (CUT, "s.len() < 4"),
    "a part of a text": (CUT, 's == "abc"'),
    "what a part of a text contains": (CUT, 's.contains("b")'),
    "a text in capitals": ('val s = "ab".upper()\n', 's == "AB"'),
    "how a text starts": ("", '"abc".starts_with("a")'),
    "where a text has another": ('val at = "abc".index_of("c")\n', "at != null"),
    "a number cut from a fraction": ("val n = Int(2.5 * 2.0)\n", "n == 5"),
}
for name, (before, asks) in CONSTANT.items():
    OWN["an element chosen by " + name] = ("", before + "if %s { put(pages[i]) } else { put(pages[i / 4]) }" % asks, 8)
    RACES["an element chosen by %s, and one for two turns" % name] = ("", before + "if %s { put(pages[i]) } else { put(pages[i / 4]) }\nput(pages[i / 2])" % asks)


def program(decls, body, before="", inline=False):
    return (HEAD + "func i0() -> Int { return 0 }\n" + (decls + "\n" if decls else "") +
            "func turn(i: Int) {\n%s\n}\nfunc main() {\n" % indent("" if inline else body, 4) + (indent(before, 4) + "\n" if before else "") +
            '    for i in range(8) parallel {\n%s\n    }\n    println("{total()}")\n}\n' % (indent(body, 8) if inline else "        turn(i)"))


def cells():
    out = []
    for name, c in RACES.items():
        out.append((name, "race", program(c[0], c[1], c[2] if len(c) > 2 else "", len(c) > 3), None))
    for name, c in OWN.items():
        out.append((name, "own", program("\n".join(x for x in (c[0], c[3] if len(c) > 3 else "") if x), c[1],
                                         c[4] if len(c) > 4 else "", len(c) > 5), c[2]))
    return out


def judge(args):
    ironc, tmp, i, (name, kind, src, count), run = args
    path = os.path.join(tmp, "s%d.iron" % i)
    with open(path, "w") as f:
        f.write(src)
    bad = []
    for mode in ("off", "on", "strict") if kind == "race" else ("off",):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=120)
        text = r.stdout + r.stderr
        codes = set(re.findall(r"error\[(E\d+)\]", text))
        if kind == "own" and r.returncode:
            bad.append("own %s: refused: %s" % (name, text[:500]))
        elif kind == "race" and mode == "off" and codes != {"E0380"}:
            bad.append("race %s (off): %s" % (name, text[:500] if codes else "accepted"))
        elif kind == "race" and mode == "off" and SAYS.get(name, "") not in text:
            bad.append("race %s: does not say %s: %s" % (name, SAYS[name], text[:500]))
        elif kind == "race" and not r.returncode:
            bad.append("race %s (%s): accepted" % (name, mode))
    if bad or kind == "race" or not run:
        return bad, 0
    exe = os.path.join(tmp, "s%d.out" % i)
    b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300)
    if b.returncode:
        return ["own %s: does not build: %s" % (name, (b.stdout + b.stderr)[:500])], 0
    r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    if r.returncode or (count is not None and r.stdout.strip() != str(count)):
        bad.append("own %s: printed %r, not %s (exit %d)" % (name, r.stdout[:80], count, r.returncode))
    return bad, 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--no-run", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--emit")
    a = ap.parse_args()
    table = [c for c in cells() if re.search(a.only, c[1] + " " + c[0])]
    if a.emit:
        os.makedirs(a.emit, exist_ok=True)
        for name, kind, src, _ in table:
            with open(os.path.join(a.emit, re.sub(r"\W+", "_", kind + " " + name) + ".iron"), "w") as f:
                f.write(src)
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            got = list(pool.map(judge, [(os.path.abspath(a.ironc), tmp, i, c, not a.no_run) for i, c in enumerate(table)]))
    bad = [b for x, _ in got for b in x]
    for b in bad:
        print(b)
    races = sum(1 for c in table if c[1] == "race")
    print("turn_state_matrix %s: %d races refused, %d ordered programs accepted, %d of them run, %d wrong"
          % ("FAILED" if bad else "OK", races, len(table) - races, sum(n for _, n in got), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
