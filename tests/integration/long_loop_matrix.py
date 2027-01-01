#!/usr/bin/env python3
"""The matrix of #4012 and #4030: a long loop of `main` makes objects, lists,
tuples, maps or views, or lends values, before a parallel `for` whose turns do
different things for what the loop came to.

Each shape has the number that it comes to when it runs. With
`if NUMBER { COUNT.set(1) }` before the parallel `for`:

    race   the turns meet when COUNT is 1: E0380 without the checker too.
    own    the turns meet when it is not: accepted without the checker.
    other  COUNT is set when it is another number, and the turns meet then:
           accepted, or else a wrong number was believed.

A shape in GAPS or in UNTOLD is not followed: all three are accepted, and a race
that is told there now belongs in SHAPES.

Usage: long_loop_matrix.py IRONC [--jobs N] [--only REGEX] [--run]
  --run  builds and runs each shape, and compares the number that is written
         here with what the program prints
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = """import atomic
object Page { var n: Int
    init() { self.n = 0 } }
val pages: [shared Page] = [shared Page(), shared Page(), shared Page(), shared Page(), shared Page(), shared Page(), shared Page(), shared Page()]
val COUNT = AtomicInt.new(0)
func put(p: shared Page) { p.n += 1 }
object Acc { var t: Int
    init() { self.t = 0 }
    func add(k: Int) { self.t = (self.t + k) % 1000 } }
"""

TWO = r"""
func two(k: Int) -> (Int, Int) { return (k, k + 1) }
"""

LENT = r"""
func look(a: Acc, k: Int) -> Int {
    if a.t < 0 { println("x") }
    return a.t + k }
interface Ask { readonly func ask(k: Int) -> Int }
object One impl Ask { val n: Int
    readonly func ask(k: Int) -> Int { return k + self.n } }
"""

THINGS = r"""
object Hold { val h: shared Acc
    var n: Int
    var ys: [Int]
    init(h: shared Acc, n: Int) {
        self.h = h
        self.n = n
        self.ys = [n, 1]
    }
    func go(k: Int) {
        self.n += k
        self.h.add(self.n)
        self.ys[1] = self.n
        self.ys.push(k)
    } }
object Pt { val x: Int
    val y: Int }
object Two { var a: Acc
    var p: Pt
    init(k: Int) {
        self.a = Acc()
        self.p = Pt(k, 2)
        self.a.add(k)
    } }
func mk(k: Int) -> Acc {
    var a = Acc()
    a.add(k)
    return a
}
func mks(k: Int) -> shared Acc {
    val a = shared Acc()
    a.add(k * 2)
    return a
}
func mkl(k: Int) -> [Int] {
    var xs: [Int] = []
    xs.push(k)
    xs.push(3)
    return xs
}
func see(a: Acc, k: Int) -> Int { return a.t + k }
func change(var a: Acc, k: Int) { a.t = (a.t * 3 + k) % 997 }
func both(k: Int) -> (Int, Acc) { return (k, mk(k)) }
func sumv(v: View[Int]) -> Int {
    var s = 0
    for x in v { s += x }
    return s
}
var GM: Map[Int, Int] = Map()
"""

MORE = r"""
object Hold { val h: shared Acc
    var n: Int
    var ys: [Int]
    init(h: shared Acc, n: Int) {
        self.h = h
        self.n = n
        self.ys = [n, 1]
    }
    func go(k: Int) { self.n += k
        self.h.add(self.n)
        self.ys.push(k) } }
object Pt { val x: Int
    val y: Int }
object In { var a: Acc
    var h: shared Acc
    init(a: Acc, h: shared Acc) { self.a = a
        self.h = h
        self.a.add(1)
        self.h.add(1) } }
object Sel { var n: Int
    init(k: Int) { self.n = 1
        for j in range(3) { self.n += j * k }
        if k % 2 == 0 { self.n = 5 } } }
object Early { var n: Int
    init(k: Int) { self.n = k
        if k <= 10 { self.n = 99 } } }
var G = Acc()
var GS = shared Acc()
var GL = [1, 2, 3]
var GM: Map[Int, Int] = Map()
var N = 0
func bump() -> Int { N += 1
    return N }
func mk(k: Int) -> Acc { var a = Acc()
    a.add(k)
    return a }
func same(h: shared Acc) -> shared Acc { return h }
func partof(h: shared Acc) -> shared Acc { val w = Hold(h, 1)
    return w.h }
func newest(k: Int) -> shared Acc { for j in range(5) { val a = shared Acc()
        a.add(j)
        if j == k % 5 { return a } }
    return shared Acc() }
func lookg(a: Acc, k: Int) -> Int { G.t = k % 100
    return a.t }
func lookl(xs: [Int], k: Int) -> Int { return xs[k % xs.len()] }
func chg(var a: Acc, var n: Int) { a.t += 1
    n += a.t }
func rec(k: Int) -> [Int] { if k <= 0 { return [1] }
    var xs = rec(k - 1)
    xs.push(k)
    return xs }
func ptr(k: Int) -> (shared Acc, Int) { return (GS, k) }
func cp(a: Acc) -> Acc { return a }
func memo(k: Int) -> Int { if GM.has(k) { return GM.get(k) }
    GM.put(k, k * 2)
    return k * 2 }
func if_i(b: Bool) -> Int { if b { return 1 }
    return 0 }
"""

GROWS = r"""
object Hold { val h: shared Acc
    var n: Int
    var ys: [Int]
    init(h: shared Acc, n: Int) {
        self.h = h
        self.n = n
        self.ys = [n, 1]
    }
    func go(k: Int) { self.n += k
        self.h.add(self.n)
        self.ys.push(k) } }
object Pt { val x: Int
    val y: Int }
object In { var a: Acc
    var h: shared Acc
    init(a: Acc, h: shared Acc) { self.a = a
        self.h = h
        self.a.add(1)
        self.h.add(1) } }
object Sel { var n: Int
    init(k: Int) { self.n = 1
        for j in range(3) { self.n += j * k }
        if k % 2 == 0 { self.n = 5 } } }
object Early { var n: Int
    init(k: Int) { self.n = k
        if k <= 10 { self.n = 99 } } }
var G = Acc()
var GS = shared Acc()
var GL = [1, 2, 3]
var GM: Map[Int, Int] = Map()
var N = 0
func bump() -> Int { N += 1
    return N }
func mk(k: Int) -> Acc { var a = Acc()
    a.add(k)
    return a }
func same(h: shared Acc) -> shared Acc { return h }
func partof(h: shared Acc) -> shared Acc { val w = Hold(h, 1)
    return w.h }
func newest(k: Int) -> shared Acc { for j in range(5) { val a = shared Acc()
        a.add(j)
        if j == k % 5 { return a } }
    return shared Acc() }
func lookg(a: Acc, k: Int) -> Int { G.t = k % 100
    return a.t }
func lookl(xs: [Int], k: Int) -> Int { return xs[k % xs.len()] }
func chg(var a: Acc, var n: Int) { a.t += 1
    n += a.t }
func rec(k: Int) -> [Int] { if k <= 0 { return [1] }
    var xs = rec(k - 1)
    xs.push(k)
    return xs }
func ptr(k: Int) -> (shared Acc, Int) { return (GS, k) }
func cp(a: Acc) -> Acc { return a }
func memo(k: Int) -> Int { if GM.has(k) { return GM.get(k) }
    GM.put(k, k * 2)
    return k * 2 }
func if_i(b: Bool) -> Int { if b { return 1 }
    return 0 }
func grow(k: Int) -> Int { GM.put(k % 7, k)
    return GM.len() }
"""

GROWN = r"""
object Hold { val h: shared Acc
    var n: Int
    var ys: [Int]
    init(h: shared Acc, n: Int) {
        self.h = h
        self.n = n
        self.ys = [n, 1]
    }
    func go(k: Int) { self.n += k
        self.h.add(self.n)
        self.ys.push(k) } }
object Pt { val x: Int
    val y: Int }
object In { var a: Acc
    var h: shared Acc
    init(a: Acc, h: shared Acc) { self.a = a
        self.h = h
        self.a.add(1)
        self.h.add(1) } }
object Sel { var n: Int
    init(k: Int) { self.n = 1
        for j in range(3) { self.n += j * k }
        if k % 2 == 0 { self.n = 5 } } }
object Early { var n: Int
    init(k: Int) { self.n = k
        if k <= 10 { self.n = 99 } } }
var G = Acc()
var GS = shared Acc()
var GL = [1, 2, 3]
var GM: Map[Int, Int] = Map()
var N = 0
func bump() -> Int { N += 1
    return N }
func mk(k: Int) -> Acc { var a = Acc()
    a.add(k)
    return a }
func same(h: shared Acc) -> shared Acc { return h }
func partof(h: shared Acc) -> shared Acc { val w = Hold(h, 1)
    return w.h }
func newest(k: Int) -> shared Acc { for j in range(5) { val a = shared Acc()
        a.add(j)
        if j == k % 5 { return a } }
    return shared Acc() }
func lookg(a: Acc, k: Int) -> Int { G.t = k % 100
    return a.t }
func lookl(xs: [Int], k: Int) -> Int { return xs[k % xs.len()] }
func chg(var a: Acc, var n: Int) { a.t += 1
    n += a.t }
func rec(k: Int) -> [Int] { if k <= 0 { return [1] }
    var xs = rec(k - 1)
    xs.push(k)
    return xs }
func ptr(k: Int) -> (shared Acc, Int) { return (GS, k) }
func cp(a: Acc) -> Acc { return a }
func memo(k: Int) -> Int { if GM.has(k) { return GM.get(k) }
    GM.put(k, k * 2)
    return k * 2 }
func if_i(b: Bool) -> Int { if b { return 1 }
    return 0 }
func grow(k: Int) -> Int { GM.put(k % 7, k)
    return k % 7 }
"""

LENDS = r"""
func look(a: Acc, k: Int) -> Int {
    if a.t < 0 { println("x") }
    return a.t + k }
interface Ask { readonly func ask(k: Int) -> Int }
object One impl Ask { val n: Int
    readonly func ask(k: Int) -> Int { return k + self.n } }
func inner(q: Ask, a: Acc) -> Int {
    var s = 0
    for j in range(5) { s += look(a, q.ask(j)) }
    return s }
var GX = Acc()
var GL: [shared Acc] = []
"""

INDEX = r"""
var l9 = [1, 2, 3, 4, 5]
var GM: Map[Int, Int] = Map()
var GT = [5, 6]
object B { var xs: [Int]
    init() { self.xs = [1, 2, 3, 4] } }
val GB = shared B()
func un(k: Int) -> Int { return Int(Float(k) * 0.0 + 3.7) & 3 }
"""

LISTS = r"""
var X: [Int] = []
"""

BEFORE = r"""
val a = shared Acc()
val b = shared Acc()
var hs = [a, b]
"""

NEXT = r"""
var calls = 0
val one = shared Page()
func next() -> shared Page {
    calls += 1
    return one
}
"""

KEEP = r"""
var calls = 0
val one = shared Page()
object Keep { val h: shared Page
    var n: Int
    init(h: shared Page, n: Int) {
        self.h = h
        self.n = n } }
func bump() -> Int {
    calls += 1
    return calls
}
"""

AT = r"""
var calls = 0
val one = shared Page()
var xs = [0, 0, 0]
func at() -> Int {
    calls += 1
    return calls % 3
}
"""

UNREAD = r"""
var calls = 0
func at(k: Int) -> Int {
    calls += 1
    match k % 3 { 0 -> { return 1 }
        else -> { return 2 } }
    return 0
}
"""

INC = r"""
func inc(var n: Int) { n += 1 }
"""

NINE = r"""
func nine(k: Int) -> (Int, Int, Int, Int, Int, Int, Int, Int, Int) { return (k, 1, 2, 3, 4, 5, 6, 7, 8) }
"""

ROWS = r"""
object P { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n += k } }
object Hs { var rows: [[Int]]
    init() { self.rows = [[1, 2], [3], [4], [5, 6]] } }
var GP = [P(1), P(2), P(3), P(4)]
var GF: [P; 4] = [P(1), P(2), P(3), P(4)]
var GR = [[1, 2], [3, 4], [5, 6], [7, 8]]
val GH = shared Hs()
func hundred(var p: P) { p.n = 100 }
"""

# What #4030 added: functions that call themselves, `init`s with a name, maps
# with objects, sums over a map and functions given to a stage.
CARRY = MORE + r"""
func five() -> Int { G.t = (G.t + 5) % 700
    return 1 }
func two(a: Acc, k: Int) -> Int { return a.t + k }
func recm(k: Int) -> Acc { if k <= 0 { return Acc() }
    var a = recm(k - 1)
    a.add(k)
    return a }
func depth(xs: [Int], k: Int) -> Int { if k <= 0 { return xs.sum() }
    var ys = [k, xs[0]]
    return depth(ys, k - 1) + 1 }
func fibs(k: Int) -> Int { if k < 2 { return k }
    return fibs(k - 1) + fibs(k - 2) }
object St { var n: Int
    init(k: Int) { self.n = k }
    init twice(k: Int) { self.n = k * 2 }
    static func of(k: Int) -> St { return St(k + 1) }
    static func me(k: Int) -> Self { return Self(k + 3) }
    static func pl(k: Int) -> Int { return k * 2 } }
var MS: [Map[Int, Int]] = [Map(), Map()]
var MO: Map[Int, Acc] = Map()
var F4: [Int; 4] = [1, 2, 3, 4]
var AL: [Acc] = [Acc(), Acc(), Acc()]
func chgel(var xs: [Acc], k: Int) { xs[k % 3].t = (xs[k % 3].t + k) % 91 }
func seeel(xs: [Acc], k: Int) -> Int { return xs[k % 3].t }
func sum4(a: [Int; 4]) -> Int { return a[0] + a[1] * 2 + a[2] * 3 + a[3] * 5 }
"""

DEEP = CARRY + r"""
func hrec(k: Int) -> shared Acc { if k <= 0 { return GS }
    return hrec(k - 1) }
func lrec(k: Int) -> [shared Acc] { if k <= 0 { return [GS] }
    var xs = lrec(k - 1)
    xs.push(GS)
    return xs }
func even(k: Int) -> [Int] { if k <= 0 { return [0] }
    var xs = odd(k - 1)
    xs.push(k)
    return xs }
func odd(k: Int) -> [Int] { if k <= 0 { return [1] }
    var xs = even(k - 1)
    xs.push(k * 2)
    return xs }
func addto(var n: Int, m: Map[Int, Int]) { for (k, v) in m { n += v + G.t } }
func apply(k: Int, xs: [Int]) -> Int { return xs.map(func(x: Int) -> Int { return x * k }).sum() }
func early(xs: [Int]) -> Int { return xs.reduce(1, func(a: Int, x: Int) -> Int { if x > 5 { return a }
        for j in range(3) { if j == x { return a + j } }
        return a * 2 % 1000 }) }
object Bx { var m: Map[Int, Int]
    var ys: [Int]
    init() { self.m = Map()
        self.ys = [1, 2, 3] } }
var BX = Bx()
var MH: Map[Int, shared Acc] = Map()
var MSO: Map[String, Acc] = Map()
nocopy object Ncc { var n: Int
    var a: Acc
    init(k: Int) { self.n = k
        self.a = Acc() }
    func go(k: Int) -> Int { self.n = (self.n + k) % 97
        self.a.add(k)
        return self.n } }
var NG = Ncc(1)
func seen(a: Ncc, k: Int) -> Int { NG.n = k % 50
    return a.n }
func mkn(k: Int) -> Ncc { return Ncc(k) }
"""

COUNTED = DEEP + r"""
func uf(k: Int) -> Int { return Int(Float(k) * 0.0 + 3.7) }
object Pr { val h: shared Acc
    var n: Int
    init(h: shared Acc, n: Int) { self.h = h
        self.n = n } }
var MP: Map[Int, Pr] = Map()
val GA = shared Acc()
val GB2 = shared Acc()
func own(k: Int) -> Int { var n = 0
    val f = func() -> Int { n += 1
        return n }
    return f() + f() * k }
"""

KINDS = r"""
object Dr { var n: Int
    init(k: Int) { self.n = k }
    drop { println("d") } }
var ENDS = 0
object Dg { var n: Int
    init(k: Int) { self.n = k }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object Cp { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS + 1) % 1009 } }
nocopy object Nc { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 77 } }
object Gen[T] { var v: T
    var n: Int
    init(v: T) { self.v = v
        self.n = 1 } }
enum Col { Red, Green, Blue }
enum Opt { Non, Som(Int) }
interface Shape { readonly func area() -> Int }
object Sq impl Shape { val s: Int
    readonly func area() -> Int { return self.s * self.s } }
object Ci impl Shape { val s: Int
    readonly func area() -> Int { return self.s * 3 } }
object Fld { var c: Col
    var n: Int
    init(k: Int) { self.c = Col.Red
        self.n = k } }
object Nul { var h: shared Acc?
    var n: Int
    init(k: Int) { self.h = null
        self.n = k } }
object Sh { var s: Shape
    init(s: Shape) { self.s = s.copy() } }
object Fn { var f: func(Int) -> Int
    init(f: func(Int) -> Int) { self.f = f } }
func dbl(k: Int) -> Int { return k * 2 }
"""

LENT_ELEMENT = r"""
object Ob { var n: Int
    init(n: Int) { self.n = n } }
object Oh { var o: [Ob; 3]
    init() { self.o = [Ob(1), Ob(2), Ob(3)] } }
var FA: [Int; 4] = [1, 2, 3, 4]
var OB: [Ob; 3] = [Ob(1), Ob(2), Ob(3)]
var RW: [[Int; 2]; 2] = [[1, 2], [3, 4]]
var OH = Oh()
val HS = shared Oh()
func by_name(var s: Int) -> Int {
    var q = 0
    for k in range(3000) {
        q = 0
        s = k % 1009
        for x in FA { s = (s + x) % 1009
            q = (q * 2 + x) % 1009 }
    }
    return q + s }
func by_name_each(var s: Int) -> Int {
    var q = 0
    for k in range(3000) {
        q = 0
        s = k % 1009
        FA.forEach(func(x: Int) { s = (s + x) % 1009
            q = (q * 2 + x) % 1009 })
    }
    return q + s }
func both(var s: Int, var ys: [Int; 4]) -> Int {
    var q = 0
    for k in range(3000) {
        val f = func(x: Int) -> Int { return x + 1 }
        s = (s + k) % 1009
        q = f(q + ys[2]) % 1009
        for x in ys { s = (s + x) % 1009
            q = (q * 2 + x + ys[2]) % 1009 }
    }
    return q + s }
"""

# name: (declarations, what `main` does, the number, what it comes to)
SHAPES = {
    "600 entries, string keys": ("", 'var s: Map[String, Int] = Map()\nfor k in range(600) { s.put("k{k}", k) }',
        "s.len()", 600),
    "900 entries, string keys": ("", 'var s: Map[String, Int] = Map()\nfor k in range(900) { s.put("k{k}", k) }',
        "s.len()", 900),
    "600 strings in a set": ("", 'var s: Set[String] = Set()\nfor k in range(600) { s.add("k{k}") }',
        "s.len()", 600),
    "600 entries, string values": ("", 'var s: Map[Int, String] = Map()\nfor k in range(600) { s.put(k, "k{k}") }',
        "s.len()", 600),
    "600 entries beside a string": ("", 'var s: Map[Int, Int] = Map()\nvar z = "a"\nfor k in range(600) {\n    s.put(k, k)\n    z = "b" }\nvar t = 0\nif z == "b" { t = s.len() }',
        "t", 600),
    "object": ("", "var t = 0\nfor k in range(30011) {\n    var a = Acc()\n    a.add(k)\n    t = (t + a.t) % 1000\n}",
        "t", 55),
    "list": ("", "var t = 0\nfor k in range(30011) {\n    val ys = [k, 2]\n    t = (t * 3 + ys[0] + ys[1]) % 1000\n}",
        "t", 427),
    "tuple": (TWO, "var t = 0\nfor k in range(30011) {\n    val (a, b) = two(k)\n    t = (t * 3 + a * b) % 1000\n}",
        "t", 788),
    "map": ("", "var m: Map[Int, Int] = Map()\nfor k in range(30011) { m.put(k % 3, k) }",
        "m.get(1)", 30010),
    "view": ("", "val xs = [1, 2, 3]\nval v = xs.view()\nvar t = 0\nfor k in range(30011) { t = (t * 3 + v[k % 3]) % 1000 }",
        "t", 639),
    "shared list": ("", "val xs = shared [1, 2, 3]\nfor k in range(30011) { xs[k % 3] += k }",
        "xs[1]", 150115024),
    "map fn writes": ("", "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int {\n    xs[50] = 5\n    return x\n})",
        "xs[50]", 5),
    "copies": (LENT, "var a = Acc()\nval q: Ask = One(1)\nvar t = 0\nfor k in range(600) {\n    t = (t + look(a, q.ask(k))) % 1000\n    a.t = t\n}",
        "t", 150),
    "positional": (THINGS, "var t = 0\nfor k in range(30011) {\n    val p = Pt(k, 3)\n    t = (t + p.x * p.y) % 1000\n}",
        "t", 165),
    "no name": (THINGS, "var t = 0\nfor k in range(30011) { t = (t + Pt(k, 3).x) % 1000 }",
        "t", 55),
    "nested": (THINGS, "var t = 0\nfor k in range(30011) {\n    var w = Two(k)\n    w.a.add(w.p.x)\n    t = (t + w.a.t) % 1000\n}",
        "t", 110),
    "returned": (THINGS, "var t = 0\nfor k in range(30011) { t = (t + mk(k).t) % 1000 }",
        "t", 55),
    "returned named": (THINGS, "var t = 0\nfor k in range(30011) {\n    val a = mk(k)\n    val b = mk(k + 1)\n    t = (t * 3 + a.t + b.t) % 1000\n}",
        "t", 135),
    "returned shared": (THINGS, "var t = 0\nfor k in range(30011) {\n    val a = mks(k)\n    val b = a\n    b.add(1)\n    t = (t * 3 + a.t) % 1000\n}",
        "t", 135),
    "returned list": (THINGS, "var t = 0\nfor k in range(30011) {\n    val a = mkl(k)\n    t = (t * 3 + a[0] + a.len()) % 1000\n}",
        "t", 427),
    "holds outer": (THINGS, "val h = shared Acc()\nfor k in range(30011) {\n    var w = Hold(h, k)\n    w.go(3)\n}",
        "h.t", 88),
    "holds outer 2": (THINGS, "val h = shared Acc()\nvar t = 0\nfor k in range(30011) {\n    var w = Hold(h, k)\n    w.go(3)\n    t = (t * 3 + w.ys[1] + w.ys.len() + w.h.t) % 1000\n}",
        "t", 675),
    "by value": (THINGS, "var t = 0\nfor k in range(30011) {\n    var a = Acc()\n    a.add(k)\n    t = (t + see(a, k)) % 1000\n}",
        "t", 110),
    "var param": (THINGS, "var t = 0\nfor k in range(30011) {\n    var a = Acc()\n    change(a, k)\n    change(a, t)\n    t = (t + a.t) % 1000\n}",
        "t", 10),
    "copy of": (THINGS, "var t = 0\nfor k in range(30011) {\n    var a = mk(k)\n    var b = a\n    b.add(1)\n    t = (t * 3 + a.t * 2 + b.t) % 1000\n}",
        "t", 416),
    "tuple object": (THINGS, "var t = 0\nfor k in range(30011) {\n    val (n, a) = both(k)\n    t = (t * 3 + n + a.t) % 1000\n}",
        "t", 562),
    "list of lists": (THINGS, "var t = 0\nfor k in range(30011) {\n    val g = [[k, 1], [2, k]]\n    t = (t * 3 + g[k % 2][1]) % 1000\n}",
        "t", 105),
    "list of objects": (THINGS, "var t = 0\nfor k in range(30011) {\n    var g = [Acc(), mk(k)]\n    g[k % 2].add(k)\n    t = (t * 3 + g[0].t + g[1].t) % 1000\n}",
        "t", 562),
    "list pushed": (THINGS, "var t = 0\nfor k in range(30011) {\n    var g: [Int] = []\n    for j in range(k % 4) { g.push(j * k) }\n    t = (t * 3 + g.sum() + g.len()) % 1000\n}",
        "t", 225),
    "fixed": (THINGS, "var t = 0\nfor k in range(30011) {\n    var f: [Int; 3] = [k, 1, 2]\n    f[k % 3] += 1\n    t = (t * 3 + f[0] + f[1] * 2 + f[2]) % 1000\n}",
        "t", 586),
    "shared inline": (THINGS, "var t = 0\nfor k in range(30011) {\n    val a = shared Acc()\n    a.add(k)\n    t = (t + a.t) % 1000\n}",
        "t", 55),
    "object in while": (THINGS, "var t = 0\nvar k = 0\nwhile k < 30011 {\n    var a = Acc()\n    a.add(k)\n    t = (t + a.t) % 1000\n    k += 1\n}",
        "t", 55),
    "map grows": (THINGS, "var m: Map[Int, Int] = Map()\nfor k in range(30011) { m.put(k, k * 2) }",
        "m.len() + m.get(77)", 30165),
    "map ops": (THINGS, "var m: Map[Int, Int] = Map()\nvar t = 0\nfor k in range(30011) {\n    if m.has(k % 7) { t += m.get(k % 7) }\n    m.put(k % 7, k)\n    if k % 5 == 0 { m.remove(k % 7) }\n    t = (t + m.len() + m.get_or(3, 1)) % 1000\n}",
        "t", 47),
    "map string": (THINGS, 'var m: Map[String, Int] = Map()\nfor k in range(30011) { m.put("a", m.get_or("a", 0) + k) }',
        'm.get("a")', 450315055),
    "map objects": (THINGS, "var m: Map[Int, shared Acc] = Map()\nm.put(0, shared Acc())\nm.put(1, shared Acc())\nfor k in range(30011) { m.get(k % 2).add(k) }",
        "m.get(1).t", 25),
    "map values": (THINGS, "var m: Map[Int, Acc] = Map()\nm.put(0, mk(3))\nm.put(1, mk(4))\nvar t = 0\nfor k in range(30011) { t = (t * 3 + m.get(k % 2).t) % 1000 }",
        "t", 862),
    "map in loop": (THINGS, "var t = 0\nfor k in range(30011) {\n    var m: Map[Int, Int] = Map()\n    m.put(k % 3, k)\n    t = (t + m.get_or(1, 7)) % 1000\n}",
        "t", 71),
    "map shared": (THINGS, "val m: shared Map[Int, Int] = shared Map()\nfor k in range(30011) { m.put(k % 3, k) }",
        "m.get(1)", 30010),
    "set": (THINGS, "var m: Set[Int] = Set()\nvar t = 0\nfor k in range(30011) { if m.add(k % 91) { t += k } }",
        "t + m.len()", 4186),
    "set bool": (THINGS, "var m: Map[Bool, Int] = Map()\nfor k in range(30011) { m.put(k % 2 == 0, k) }",
        "m.get(true)", 30010),
    "map global": (THINGS, "GM.clear()\nfor k in range(30011) { GM.put(k % 3, k) }",
        "GM.get(1)", 30010),
    "view len": (THINGS, "val xs = [1, 2, 3]\nval v = xs.view()\nvar t = 0\nfor k in range(30011) { t = (t * 3 + v.len()) % 1000 }",
        "t", 719),
    "view each": (THINGS, "val xs = [1, 2, 3]\nval v = xs.view()\nvar t = 0\nfor k in range(30011) { for x in v { t = (t * 3 + x + k) % 1000 } }",
        "t", 39),
    "view slice": (THINGS, "val xs = [1, 2, 3, 4, 5]\nval v = xs.view().slice(1, 4)\nvar t = 0\nfor k in range(30011) { t = (t * 3 + v[k % 3]) % 1000 }",
        "t", 212),
    "view in loop": (THINGS, "val xs = [1, 2, 3, 4, 5]\nvar t = 0\nfor k in range(30011) {\n    val v = xs.view().slice(k % 3, 4)\n    t = (t * 3 + v[0] + v.len()) % 1000\n}",
        "t", 865),
    "view of written": (THINGS, "var xs = [1, 2, 3, 4, 5]\nvar t = 0\nfor k in range(30011) {\n    xs[k % 5] = k % 10\n    t = (t * 3 + sumv(xs.view())) % 1000\n}",
        "t", 989),
    "view param": (THINGS, "val xs = [1, 2, 3]\nval v = xs.view()\nvar t = 0\nfor k in range(30011) { t = (t * 3 + sumv(v) + k) % 1000 }",
        "t", 719),
    "view long": (THINGS, "var xs: [Int] = []\nfor k in range(300) { xs.push(k) }\nval v = xs.view()\nvar t = 0\nfor k in range(30011) { t = (t * 3 + v[k % 300]) % 1000 }",
        "t", 281),
    "shared list push": (THINGS, "val xs = shared [1, 2, 3]\nfor k in range(30011) { xs.push(k) }",
        "xs.len()", 30014),
    "shared list named": (THINGS, "val xs = shared [1, 2, 3]\nval ys = xs\nfor k in range(30011) { ys[k % 3] += k }",
        "xs[1]", 150115024),
    "shared list rows": (THINGS, "val xs = shared [Acc(), Acc()]\nfor k in range(30011) { xs[k % 2].add(k) }",
        "xs[1].t", 25),
    "shared list made": (THINGS, "var t = 0\nfor k in range(30011) {\n    val xs = shared [k, 2]\n    xs[1] += k\n    t = (t * 3 + xs[1]) % 1000\n}",
        "t", 427),
    "shared list each": (THINGS, "val xs = shared [1, 2, 3]\nvar t = 0\nfor k in range(30011) { for x in xs { t = (t * 3 + x + k) % 1000 } }",
        "t", 39),
    "shared short": (THINGS, "val xs = shared [1, 2, 3]\nxs[1] = 7",
        "xs[1]", 7),
    "each fn writes": (THINGS, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nxs.forEach(func(x: Int) { xs[50] = x })",
        "xs[50]", 99),
    "for writes list": (THINGS, "var xs: [Int] = []\nfor k in range(3000) { xs.push(k) }\nfor x in xs { xs[50] = x }",
        "xs[50]", 2999),
    "in init copies": (MORE, "val h = shared Acc()\nvar b = Acc()\nvar t = 0\nfor k in range(9011) {\n    var w = In(b, h)\n    w.a.add(k)\n    w.h.add(k)\n    b.add(2)\n    t = (t * 3 + w.a.t + b.t) % 1000\n}",
        "t * 1000 + h.t", 624566),
    "loop in init": (MORE, "var t = 0\nfor k in range(9011) { t = (t * 3 + Sel(k).n) % 1000 }",
        "t", 318),
    "return in init": (MORE, "var t = 0\nfor k in range(9011) { t = (t * 3 + Early(k % 20).n) % 1000 }",
        "t", 927),
    "same handle": (MORE, "val h = shared Acc()\nfor k in range(9011) {\n    val a = same(h)\n    val b = partof(h)\n    a.add(1)\n    b.add(k)\n}",
        "h.t", 566),
    "returned in loop": (MORE, "var t = 0\nfor k in range(9011) {\n    val a = newest(k)\n    a.add(1)\n    t = (t * 3 + a.t) % 1000\n}",
        "t", 29),
    "global handle in new": (MORE, "for k in range(9011) {\n    var w = Hold(GS, k)\n    w.go(2)\n    GS.add(w.n)\n}",
        "GS.t", 154),
    "order of effects": (MORE, "var t = 0\nfor k in range(9011) {\n    val p = Pt(bump(), bump())\n    t = (t * 3 + p.x - p.y * 2) % 1000\n}",
        "t", -281),
    "order in list": (MORE, "var t = 0\nfor k in range(9011) {\n    val p = [bump(), N, bump()]\n    t = (t * 3 + p[0] - p[1] * 2 + p[2]) % 1000\n}",
        "t", 573),
    "order in tuple": (MORE, "var t = 0\nfor k in range(9011) {\n    val (a, b) = (N, bump())\n    t = (t * 3 + a - b * 2) % 1000\n}",
        "t", -927),
    "order map put": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(bump() % 5, bump()) }",
        "m.get(1) * 7 + m.len()", 126159),
    "tuple handle": (MORE, "for k in range(9011) {\n    val (h, n) = ptr(k)\n    h.add(n)\n}",
        "GS.t", 555),
    "copy returned": (MORE, "var a = Acc()\nvar t = 0\nfor k in range(9011) {\n    var b = cp(a)\n    b.add(k)\n    a.add(1)\n    t = (t * 3 + b.t + a.t) % 1000\n}",
        "t", 916),
    "memo": (MORE, "var t = 0\nfor k in range(9011) { t = (t * 3 + memo(k % 50)) % 1000 }",
        "t + GM.len()", 612),
    "memo long": (MORE, "var t = 0\nfor k in range(5011) { t = (t * 3 + memo(k)) % 1000 }",
        "t + GM.len() + GM.get(4000)", 13573),
    "var param new": (MORE, "var t = 0\nfor k in range(9011) {\n    var a = Acc()\n    chg(a, t)\n    chg(a, t)\n    t = t % 1000\n}",
        "t", 33),
    "assign object": (MORE, "var a = Acc()\nfor k in range(9011) {\n    if k % 7 == 0 { a = mk(k) }\n    a.add(1)\n}",
        "a.t", 11),
    "assign copy": (MORE, "var a = Acc()\nvar b = Acc()\nfor k in range(9011) {\n    a = b\n    b.add(k)\n    a.add(1)\n}",
        "a.t * 1000 + b.t", 546555),
    "assign list": (MORE, "var xs = [1, 2]\nfor k in range(9011) {\n    if xs.len() > 6 { xs = [k] }\n    xs.push(k)\n}",
        "xs.len() * 100000 + xs[0]", 709005),
    "assign global list": (MORE, "for k in range(9011) {\n    if GL.len() > 6 { GL = [k, k] }\n    GL.push(k)\n}",
        "GL.len() * 100000 + GL[1]", 409009),
    "shared object assigned": (MORE, "val h = shared Acc()\nval h2 = h\nh.t = 4\nfor k in range(9011) { h2.t = (h.t + k) % 1000 }",
        "h.t", 559),
    "copy of list": (MORE, "var xs = [1, 2, 3]\nvar t = 0\nfor k in range(9011) {\n    var ys = xs.copy()\n    ys.push(k)\n    xs[0] = ys[3] % 9\n    t = (t * 3 + ys.sum() + xs.len()) % 1000\n}",
        "t", 162),
    "slice copies": (MORE, "var xs = [1, 2, 3, 4]\nvar t = 0\nfor k in range(9011) {\n    var ys = xs[1..3]\n    ys[0] += 1\n    xs[1] = k % 9\n    t = (t * 3 + ys[0] + xs[2]) % 1000\n}",
        "t", 138),
    "view sees writes": (MORE, "var xs = [1, 2, 3, 4]\nvar t = 0\nfor k in range(9011) {\n    xs[k % 4] = k % 9\n    val v = xs.view()\n    t = (t * 3 + v[1] + v.len()) % 1000\n}",
        "t", 350),
    "view mut": (MORE, "var xs = [1, 2, 3, 4]\nfor k in range(9011) {\n    var v = xs.view_mut()\n    v[k % 4] += k\n}",
        "xs[1]", 10149767),
    "map copy": (MORE, "var m: Map[Int, Int] = Map()\nm.put(1, 5)\nvar t = 0\nfor k in range(9011) {\n    var c = m.copy()\n    c.put(2, k)\n    m.put(1, k % 9)\n    t = (t * 3 + c.get(1) + c.len() + m.len()) % 1000\n}",
        "t", 712),
    "map two names": (MORE, "val m = shared Map[Int, Int]()\nval n = m\nfor k in range(9011) {\n    m.put(k % 5, k)\n    if n.has(3) { n.remove(3) }\n}",
        "m.len() * 100000 + n.get(2)", 409007),
    "map in object": (MORE, "var m: Map[Int, [Int]] = Map()\nm.put(0, [1, 2])\nm.put(1, [3, 4])\nvar t = 0\nfor k in range(9011) { t = (t * 3 + m.get(k % 2)[1]) % 1000 }",
        "t", 432),
    "map negative": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(0 - k % 5, k) }",
        "m.get(-3)", 9008),
    "map strings long": (MORE, 'var m: Map[String, Int] = Map()\nm.put("b", 4)\nfor k in range(9011) {\n    if k % 3 == 0 { m.put("a\\n", k) } else { m.put("b", m.get("b") + 1) }\n}',
        'm.get("b") * 10000 + m.get("a\\n")', 60119009),
    "map uint8": (MORE, "var m: Map[UInt8, Int] = Map()\nfor k in range(9011) { m.put(UInt8(k % 250), k) }",
        "m.len() * 100000 + m.get(UInt8(249))", 25008999),
    "map long later": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k * 3, k) }\nm.remove(6)\nm.put(7, 70)\nm.put(9, 90)\nif m.has(6) { m.put(1, 1) }",
        "m.len() * 100 + m.get(9) + m.get_or(6, 3)", 300093),
    "map long copied": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k * 3, k) }\nvar c = m.copy()\nm.put(3, 50)\nc.put(9, 60)",
        "m.get(3) * 100 + c.get(3) + c.get(9) + m.get(9)", 5064),
    "map long cleared": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k * 3, k) }\nm.clear()\nm.put(3, 50)",
        "m.len() * 100 + m.get(3)", 150),
    "map long shared": (MORE, "val m = shared Map[Int, Int]()\nval n = m\nfor k in range(3000) { m.put(k, k) }\nn.put(5, 77)",
        "m.get(5)", 77),
    "map long taken": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k, k) }\nvar n = m.take()\nn.put(5, 77)",
        "n.get(5) + m.len()", 77),
    "set long": (MORE, "var s: Set[Int] = Set()\nfor k in range(5000) { s.add(k * k % 1009) }\ns.remove(4)\nval b = s.add(4)",
        "s.len() * 10 + (if_i(b))", 5051),
    "nested obj list": (MORE, "var os = [mk(1), mk(2)]\nvar t = 0\nfor k in range(9011) {\n    for o in os { t = (t * 3 + o.t) % 1000 }\n    os[k % 2] = mk(k)\n}",
        "t", 832),
    "put key call": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(bump() % 5, k) }",
        "m.len()", 5),
    "put value call": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(k % 5, bump()) }",
        "m.len()", 5),
    "put named": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) {\n    val a = bump() % 5\n    val b = bump()\n    m.put(a, b)\n}",
        "m.get(1)", 18022),
    "uint8 local": (MORE, "var t = 0\nfor k in range(9011) {\n    val u = UInt8(k % 250)\n    t = (t + Int(u)) % 1000\n}",
        "t", 555),
    "uint8 map": (MORE, "var m: Map[UInt8, Int] = Map()\nfor k in range(9011) {\n    val u = UInt8(k % 250)\n    m.put(u, k)\n}",
        "m.len()", 250),
    "uint8 key read": (MORE, "var m: Map[UInt8, Int] = Map()\nfor k in range(9011) {\n    val u = UInt8(k % 5)\n    m.put(u, k)\n}",
        "m.len()", 5),
    "long shared no other": (MORE, "val m = shared Map[Int, Int]()\nfor k in range(3000) { m.put(k, k) }",
        "m.get(5)", 5),
    "long shared len": (MORE, "val m = shared Map[Int, Int]()\nfor k in range(3000) { m.put(k, k) }",
        "m.len()", 3000),
    "long shared small": (MORE, "val m = shared Map[Int, Int]()\nfor k in range(3000) { m.put(k % 50, k) }",
        "m.get(5)", 2955),
    "long taken len": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k, k) }\nvar n = m.take()",
        "n.len()", 3000),
    "small taken": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k % 50, k) }\nvar n = m.take()",
        "n.get(5)", 2955),
    "foreach no handle": (MORE, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nxs.forEach(func(x: Int) { xs[99] = 7 })",
        "xs[99]", 7),
    "foreach handle only": (MORE, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval s = shared Acc()\nxs.forEach(func(x: Int) { s.add(x) })",
        "s.t", 950),
    "long list taken": (MORE, "var xs: [Int] = []\nfor k in range(3000) { xs.push(k) }\nvar ys = xs.take()\nys[4] = 9",
        "ys[4] + ys[5] + ys.len() + xs.len()", 3014),
    "long list taken pushed": (MORE, "var xs: [Int] = []\nfor k in range(3000) { xs.push(k) }\nvar ys = xs.take()\nxs.push(5)",
        "ys[7] * 10 + xs[0]", 75),
    "map crowded str val": (MORE, 'var m: Map[Int, Int] = Map()\nvar s = "a"\nfor k in range(1500) { m.put(k, k)\n    s = "b" }',
        "m.len()", 1500),
    "map crowded break": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k, k)\n    if k == 1700 { break } }",
        "m.len()", 1701),
    "map crowded nested": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(30) { for j in range(100) { m.put(k * 100 + j, j) } }",
        "m.len()", 3000),
    "map crowded global": (MORE, "for k in range(3000) { GM.put(k, k) }",
        "GM.get(2000) + GM.len()", 5000),
    "map taken cleared": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(3000) { m.put(k, k) }\nm.clear()\nfor k in range(3000) { m.put(k * 2, k) }",
        "m.get(2000) + m.len()", 4000),
    "put global then call": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(N % 5, bump()) }",
        "m.get(1) * 10 + m.len()", 90075),
    "put call then global": (MORE, "var m: Map[Int, Int] = Map()\nfor k in range(9011) { m.put(bump() % 5, N) }",
        "m.get(1) * 10 + m.len()", 90115),
    "put fills itself": (GROWS, "for k in range(9011) { GM.put(k % 3, grow(k)) }",
        "GM.get(1) * 10 + GM.len()", 77),
    "get after change": (GROWN, "var t = 0\nfor k in range(9011) { t = (t * 3 + GM.get(grow(k))) % 1000 }",
        "t", 781),
    "u8 a": (MORE, "var t = 0\nfor k in range(9011) { t = (t + Int(UInt8(k % 250))) % 1000 }",
        "t", 555),
    "u8 b": (MORE, "var t = 0\nfor k in range(9011) {\n    val u = UInt8(k % 250)\n    if u == UInt8(3) { t += 1 }\n}",
        "t", 37),
    "i32 b": (MORE, "var t = 0\nfor k in range(9011) {\n    val u = Int32(k % 250)\n    t = (t + Int(u)) % 1000\n}",
        "t", 555),
    "u32 b": (MORE, "var t = 0\nfor k in range(9011) {\n    val u = UInt32(k % 250)\n    t = (t + Int(u)) % 1000\n}",
        "t", 555),
    "copies again": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nfor k in range(300) {\n    t = (t + look(a, q.ask(k))) % 1000\n    a.t = t\n}",
        "t", 450),
    "copies while": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nvar k = 0\nwhile k < 250 {\n    t = (t + look(a, q.ask(k))) % 1000\n    a.t = t\n    k += 1\n}",
        "t", 996),
    "copies nested": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nfor k in range(10) {\n    for j in range(25) {\n        var b = Acc()\n        b.add(j)\n        t = (t + look(a, q.ask(k)) + b.t) % 1000\n        a.t = t\n    }\n}",
        "t", 844),
    "copies in call": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nfor k in range(50) {\n    t = (t + inner(q, a)) % 1000\n    a.t = t\n}",
        "t", 125),
    "keeps some": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nvar xs: [shared Acc] = []\nfor k in range(250) {\n    if k % 25 == 0 { xs.push(shared Acc()) }\n    val h = xs[k / 25]\n    h.add(look(a, q.ask(k)))\n    a.t = h.t\n}",
        "xs[3].t + xs[9].t * 1000", 220778),
    "keeps in global": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nfor k in range(250) {\n    if k % 25 == 0 { GL.push(shared Acc()) }\n    GL[k / 25].add(look(GX, q.ask(k)))\n    GX.t = GL[k / 25].t\n}",
        "GL[3].t + GL[9].t * 1000", 220778),
    "argument in flight": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nvar b = Acc()\nb.add(5)\nfor k in range(50) { t = (t + look(b, q.ask(k)) + look(Acc(), inner(q, a))) % 1000 }",
        "t", 275),
    "replaced": (LENDS, "val q: Ask = One(1)\nvar a = Acc()\nvar t = 0\nvar h = shared Acc()\nfor k in range(250) {\n    val o = h\n    h = shared Acc()\n    h.add(look(a, q.ask(o.t)))\n}",
        "h.t", 250),
    "by value changed": (MORE, "var t = 0\nfor k in range(9011) {\n    t = (t * 3 + lookg(G, k)) % 1000\n}",
        "t", 257),
    "recursive list": (MORE, "var t = 0\nfor k in range(3011) {\n    val xs = rec(k % 5)\n    t = (t * 3 + xs.sum() + xs.len()) % 1000\n}",
        "t", 626),
    "foreach late": (MORE, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nvar s = shared Acc()\nxs.forEach(func(x: Int) { xs[99] = 7\n    s.add(x) })",
        "xs[99] * 1000 + s.t", 7858),
    "foreach reads later": (MORE, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval s = shared Acc()\nxs.forEach(func(x: Int) { if x < 9 { xs[99] = 7 }\n    s.add(1) })",
        "s.t", 100),
    "#4030 lent: later arg": (CARRY, "var t = 0\nfor k in range(9011) { t = (t * 3 + two(G, five())) % 1000 }",
        "t", 78),
    "#4030 lent: G after": (CARRY, "var t = 0\nfor k in range(9011) { t = (t * 3 + lookg(G, k)) % 1000 }",
        "G.t", 10),
    "#4030 recursive: rec obj": (CARRY, "var t = 0\nfor k in range(3011) {\n    val a = recm(k % 5)\n    t = (t * 3 + a.t) % 1000\n}",
        "t", 24),
    "#4030 recursive: rec given": (CARRY, "var t = 0\nfor k in range(3011) { t = (t * 3 + depth([k, 1], k % 4)) % 1000 }",
        "t", 807),
    "#4030 recursive: rec num": (CARRY, "var t = 0\nfor k in range(3011) { t = (t * 3 + fibs(k % 7)) % 1000 }",
        "t", 912),
    "#4030 stage: map writes": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "ys.sum()", 2942),
    "#4030 stage in a loop: map sum": (CARRY, "var xs = [1, 2, 3]\nvar t = 0\nfor k in range(3011) { xs[k % 3] = k % 10\n    t = (t * 3 + xs.map(func(x: Int) -> Int { return x * 2 }).sum()) % 1000 }",
        "t", 476),
    "#4030 stage in a loop: filter len": (CARRY, "var xs = [1, 2, 3]\nvar t = 0\nfor k in range(3011) { xs[k % 3] = k % 10\n    t = (t * 3 + xs.filter(func(x: Int) -> Bool { return x > 4 }).len()) % 1000 }",
        "t", 24),
    "#4030 stage in a loop: reduce": (CARRY, "var xs = [1, 2, 3]\nvar t = 0\nfor k in range(3011) { xs[k % 3] = k % 10\n    t = xs.reduce(t, func(a: Int, x: Int) -> Int { return (a * 3 + x) % 1000 }) }",
        "t", 638),
    "#4030 stage in a loop: foreach": (CARRY, "var xs = [1, 2, 3]\nval s = shared Acc()\nfor k in range(3011) { xs[k % 3] = k % 10\n    xs.forEach(func(x: Int) { s.add(x) }) }",
        "s.t", 634),
    "#4030 stage in a loop: map named": (CARRY + 'func dd(k: Int) -> Int { return k * 2 }\n', "var xs = [1, 2, 3]\nvar t = 0\nfor k in range(3011) { xs[k % 3] = k % 10\n    t = (t * 3 + xs.map(dd).sum()) % 1000 }",
        "t", 476),
    "#4030 made: static of": (CARRY, "var t = 0\nfor k in range(9011) { val s = St.of(k)\n    t = (t * 3 + s.n) % 1000 }",
        "t", 354),
    "#4030 made: static me": (CARRY, "var t = 0\nfor k in range(9011) { val s = St.me(k)\n    t = (t * 3 + s.n) % 1000 }",
        "t", 500),
    "#4030 made: static num": (CARRY, "var t = 0\nfor k in range(9011) { t = (t * 3 + St.pl(k)) % 1000 }",
        "t", 562),
    "#4030 made: named init": (CARRY, "var t = 0\nfor k in range(9011) { val s = St.twice(k)\n    t = (t * 3 + s.n) % 1000 }",
        "t", 562),
    "#4030 maps: list of maps": (CARRY, "for k in range(9011) { MS[k % 2].put(k % 5, k % 100) }",
        "MS[0].get(3) * 100 + MS[1].get(2)", 807),
    "#4030 maps: map of obj": (CARRY, "for k in range(9011) { G.t = k % 50\n    MO.put(k % 5, G) }",
        "MO.get(3).t * 100 + MO.len()", 805),
    "#4030 maps: map get obj": (CARRY, "MO.put(1, G)\nvar t = 0\nfor k in range(9011) { G.t = k % 50\n    MO.put(k % 3, G)\n    t = (t * 3 + MO.get(1).t) % 1000 }",
        "t", 426),
    "#4030 compound: bump set": (CARRY, "var xs = [0, 0, 0]\nfor k in range(9011) { xs[N % 3] = bump() % 9 }",
        "xs[0] * 100 + xs[1] * 10 + xs[2]", 12),
    "#4030 fixed: fixed assign": (CARRY, "var a: [Int; 4] = [1, 2, 3, 4]\nfor k in range(9011) { a = F4\n    F4[k % 4] = (a[(k + 1) % 4] + k) % 100 }",
        "a[0] * 1000 + F4[1]", 19020),
    "#4030 fixed: list obj var": (CARRY, "for k in range(9011) { chgel(AL, k) }",
        "AL[0].t * 100 + AL[1].t", 1),
    "#4030 fixed: list obj see": (CARRY, "var t = 0\nfor k in range(9011) { AL[k % 3].t = k % 10\n    t = (t * 3 + seeel(AL, k + 1)) % 1000 }",
        "t", 416),
    "#4030 fixed: fixed given": (CARRY, "var t = 0\nfor k in range(9011) { F4[k % 4] = k % 10\n    t = (t * 3 + sum4(F4)) % 1000 }",
        "t", 540),
    "#4030 entries: keys len": (CARRY, "var t = 0\nfor j in range(3011) { GM.put(j % 50, j % 11)\n    t = (t * 3 + GM.keys().len()) % 1000 }",
        "t", 633),
    "#4030 entries: values sum": (CARRY, "var t = 0\nfor j in range(3011) { GM.put(j % 5, j % 11)\n    t = (t * 3 + GM.values().sum()) % 1000 }",
        "t", 195),
    "#4030 entries: closure": (CARRY, "var t = 0\nfor k in range(3011) { val f = func(x: Int) -> Int { return x + k }\n    t = (t * 3 + f(2)) % 1000 }",
        "t", 927),
    "#4030 entries: wrap u8": (CARRY, "var b: UInt8 = 1\nfor k in range(9011) { b = b * 3 + 1 }",
        "Int(b)", 8),
    "#4030 entries: wrap u32": (CARRY, "var b: UInt32 = 1\nfor k in range(9011) { b = b * 1664525 + 1013904223 }",
        "Int(b % 1000)", 614),
    "#4030 entries: wrap i32": (CARRY, "var b: Int32 = 1\nfor k in range(9011) { b = b * 1664525 + 1013904223 }",
        "Int(b % 1000)", -682),
    "#4030 kind: nocopy": (KINDS, "var t = 0\nfor k in range(9011) { var d = Nc(k % 7)\n    d.add(k)\n    t = (t * 3 + d.n) % 1000 }",
        "t", 970),
    "#4030 kind: generic": (KINDS, "var t = 0\nfor k in range(9011) { val d = Gen(k % 7)\n    t = (t * 3 + d.v + d.n) % 1000 }",
        "t", 993),
    "#4030 kind: enum": (KINDS, "var t = 0\nfor k in range(9011) { val d = Fld(k % 7)\n    t = (t * 3 + d.n) % 1000 }",
        "t", 420),
    "#4030 kind: nullable": (KINDS, "var t = 0\nfor k in range(9011) { val d = Nul(k % 7)\n    t = (t * 3 + d.n) % 1000 }",
        "t", 420),
    "#4030 negative shift: neg shift": (CARRY, "var v = -3\nval k = (v >> 4) & 3",
        "k", 3),
    "#4030 negative shift: neg shift loop": (CARRY, "var v = -30001\nvar t = 0\nfor k in range(9011) { t = (t * 3 + (((v + k) >> 2) & 7)) % 1000 }",
        "t", 547),
    "#4030 mapped: len": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "ys.len()", 100),
    "#4030 mapped: y0": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "ys[0]", 1),
    "#4030 mapped: y3": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "ys[3]", 8),
    "#4030 mapped: y50": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "ys[50]", 51),
    "#4030 mapped: x3": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "xs[3]", 7),
    "#4030 mapped: x50": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "xs[50]", 50),
    "#4030 mapped: x99": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "xs[99]", 7),
    "#4030 mapped: xsum": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 100] = 7\n    return x + 1 })",
        "xs.sum()", 2855),
    "#4030 mapped: small": (CARRY, "var xs: [Int] = []\nfor k in range(10) { xs.push(k) }\nval ys = xs.map(func(x: Int) -> Int { xs[(x + 3) % 10] = 7\n    return x + 1 })",
        "ys.sum()", 62),
    "#4030 lent: loop3": (CARRY, "var t = 0\nfor k in range(3) { t = (t * 3 + lookg(G, k)) % 1000 }",
        "t", 1),
    "#4030 lent: unset": (CARRY, "val t = lookg(G, 7)",
        "t", 0),
    "#4030 lent: local": (CARRY, "var t = 0\nvar L = Acc()\nfor k in range(3) { L.t = k\n    t = (t * 3 + two(L, k)) % 1000 }",
        "t", 10),
    "#4030 once: later arg once": (CARRY, "val t = two(G, five())",
        "t", 1),
    "#4030 once: later arg after": (CARRY, "val t = two(G, five())\nval u = two(G, five())",
        "u", 6),
    "#4030 once: list later": (CARRY + 'func pk() -> Int { GL[0] = 50\n    return 1 }\nfunc suml(a: [Int], k: Int) -> Int { return a[0] + k }\n', "val t = suml(GL, pk())",
        "t", 51),
    "#4030 once: set idx": (CARRY, "var xs = [0, 0, 0]\nxs[N] = bump()",
        "xs[0] * 10 + xs[1]", 1),
    "#4030 once: add calm": (CARRY, "var xs = [0, 0, 0]\nfor k in range(3011) { xs[k % 3] += bump() % 9 }",
        "xs[0] * 1000 + xs[1]", 4018017),
    "#4030 once: for live": (CARRY, "var xs = [1, 2, 3]\nvar s = 0\nfor x in xs { xs[2] = 9\n    s += x }",
        "s", 12),
    "#4030 once: foreach live": (CARRY, "var xs = [1, 2, 3]\nval s = shared Acc()\nxs.forEach(func(x: Int) { xs[2] = 9\n    s.add(x) })",
        "s.t", 12),
    "#4030 once: long for live": (CARRY, "var xs: [Int] = []\nfor k in range(100) { xs.push(k) }\nvar s = 0\nfor x in xs { xs[99] = 9\n    s += x }",
        "s", 4860),
    "#4030 once: loop for live": (CARRY, "var xs = [1, 2, 3]\nvar s = 0\nfor k in range(9001) { for x in xs { xs[2] = k % 9\n    s = (s + x) % 1000 } }",
        "s", 3),
    "#4030 once: named init once": (CARRY, "val s = St.twice(4)",
        "s.n", 8),
    "#4030 once: map objs once": (CARRY, "G.t = 7\nMO.put(1, G)\nG.t = 8",
        "MO.get(1).t", 7),
    "#4030 once: list maps once": (CARRY, "MS[1].put(1, 5)",
        "MS[1].get(1)", 5),
    "#4030 once: list map keys": (CARRY, "GM.put(1, 5)\nGM.put(2, 5)",
        "GM.keys().len()", 2),
    "#4030 once: vals sum": (CARRY, "GM.put(1, 5)\nGM.put(2, 6)",
        "GM.values().sum()", 11),
    "#4030 once: closure once": (CARRY, "val f = func(x: Int) -> Int { return x + 3 }",
        "f(2)", 5),
    "#4030 once: fixed copy": (CARRY, "var a: [Int; 4] = [1, 2, 3, 4]\na = F4\nF4[1] = 9",
        "a[1] * 10 + F4[1]", 29),
    "#4030 once: enum": (KINDS, "val d = Fld(4)",
        "d.n", 4),
    "#4030 once: null": (KINDS, "val d = Nul(4)",
        "d.n", 4),
    "#4030 once: iface": (KINDS, "val d = Sh(Sq(4))",
        "d.s.area()", 16),
    "#4030 once: drop": (KINDS, "for k in range(3) { val d = Dg(k + 1) }",
        "ENDS", 18),
    "#4030 deep: mutual": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + even(k % 6).sum()) % 1000 }",
        "t", 476),
    "#4030 deep: sum local": (DEEP, "var n = 0\nfor k in range(3011) { GM.put(k % 5, k % 9)\n    for (a, b) in GM { n += a * b }\n    n = n % 1000 }",
        "n", 200),
    "#4030 deep: sum if": (DEEP, "var n = 0\nvar c = 0\nfor k in range(3011) { GM.put(k % 5, k % 9)\n    for (a, b) in GM { if a > 2 and b < 7 { n += b } else { c -= a } }\n    n = n % 1000 }",
        "n * 1000 + c", 43317),
    "#4030 deep: keys sum": (DEEP, "var n = 0\nfor k in range(3011) { GM.put(k % 5, k % 9)\n    for a in GM.keys() { n += a }\n    for b in GM.values() { n += b * 2 }\n    n = n % 1000 }",
        "n", 360),
    "#4030 deep: keys str": (DEEP, "var s: Map[String, Int] = Map()\nvar n = 0\nfor k in range(3011) { s.put(\"a\", k % 7)\n    s.put(\"b\", k % 9)\n    for (a, b) in s { n += b }\n    n = n % 1000 }",
        "n", 64),
    "#4030 deep: cap param": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + apply(k % 7, [1, k % 3])) % 1000 }",
        "t", 370),
    "#4030 deep: early ret": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + early([k % 7, 2, k % 5])) % 1000 }",
        "t", 91),
    "#4030 deep: nested stage": (DEEP, "var t = 0\nvar xs = [1, 2, 3]\nfor k in range(3011) { xs[k % 3] = k % 5\n    t = (t * 3 + xs.map(func(x: Int) -> Int { return xs.filter(func(y: Int) -> Bool { return y >= x }).len() }).sum()) % 1000 }",
        "t", 438),
    "#4030 deep: stage writes": (DEEP, "var t = 0\nvar xs = [1, 2, 3]\nfor k in range(3011) { t = (t * 3 + xs.map(func(x: Int) -> Int { xs[(x + 1) % 3] = (x + k) % 6\n        return x }).sum()) % 1000 }",
        "t", 901),
    "#4030 deep: filter writes": (DEEP, "var t = 0\nvar xs = [1, 2, 3]\nfor k in range(3011) { t = (t * 3 + xs.filter(func(x: Int) -> Bool { xs[k % 3] = (x + k) % 6\n        return x > 1 }).sum()) % 1000 }",
        "t", 532),
    "#4030 deep: field stage": (DEEP, "var t = 0\nfor k in range(3011) { BX.ys[k % 3] = k % 11\n    BX.m.put(k % 4, k % 5)\n    t = (t * 3 + BX.ys.map(func(x: Int) -> Int { return x + BX.m.len() }).sum() + BX.m.values().sum()) % 1000 }",
        "t", 598),
    "#4030 deep: map handle": (DEEP, "for k in range(3011) { MH.put(k % 3, GS)\n    MH.get(k % 3).add(1) }",
        "GS.t * 10 + MH.len()", 113),
    "#4030 deep: map handle after": (DEEP, "for k in range(3011) { MH.put(k % 3, GS)\n    GS.add(k) }\nMH.get(1).add(5)",
        "GS.t", 560),
    "#4030 deep: map obj late": (DEEP, "for k in range(3011) { MO.put(k % 3, mk(k)) }\nvar a = MO.get(1)\na.add(3)",
        "MO.get(1).t * 1000 + a.t", 10013),
    "#4030 deep: map obj str": (DEEP, "for k in range(3011) { MSO.put(\"q\", mk(k))\n    G.t = MSO.get(\"q\").t }",
        "G.t", 10),
    "#4030 deep: map obj then loop": (DEEP, "for k in range(3011) { MO.put(k % 3, mk(k)) }\nvar t = 0\nfor k in range(3000) { t = (t * 3 + MO.get(k % 3).t) % 1000 }",
        "t", 0),
    "#4030 deep: map obj remove": (DEEP, "for k in range(3011) { MO.put(k % 3, mk(k))\n    if k % 4 == 0 { MO.remove(k % 3) } }",
        "MO.len()", 2),
    "#4030 deep: map obj then node": (DEEP, "for k in range(3011) { MO.put(k % 3, mk(k)) }\nMO.put(1, mk(4))\nMO.remove(0)",
        "MO.get(1).t * 1000 + MO.get(2).t + MO.len()", 4010),
    "#4030 deep: map obj local": (DEEP, "var t = 0\nfor k in range(3011) { var m: Map[Int, Acc] = Map()\n    for j in range(3) { m.put(j, mk(j + k)) }\n    t = (t * 3 + m.get(2).t + m.len()) % 1000 }",
        "t", 646),
    "#4030 deep: nc global": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + NG.go(k)) % 1000 }",
        "t * 1000 + NG.a.t", 639555),
    "#4030 deep: nc lent": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + seen(NG, k)) % 1000 }",
        "t", 781),
    "#4030 deep: nc ret": (DEEP, "var t = 0\nfor k in range(3011) { var n = mkn(k % 9)\n    t = (t * 3 + n.go(k)) % 1000 }",
        "t", 64),
    "#4030 deep: idx wrote val": (DEEP, "var xs = [0, 0, 0]\nfor k in range(3011) { xs[N % 3] = bump() % 50 + xs[N % 3] % 7 }",
        "xs[0] * 10000 + xs[1] * 100 + xs[2]", 111512),
    "#4030 deep: name add": (DEEP, "for k in range(3011) { N += bump()\n    N = N % 1000 }",
        "N", 47),
    "#4030 deep: name add once": (DEEP, "N = 3\nN += bump()",
        "N", 7),
    "#4030 deep: field add": (DEEP, "for k in range(3011) { G.t += five()\n    G.t = G.t % 800 }",
        "G.t", 611),
    "#4030 deep: field add once": (DEEP, "G.t = 3\nG.t += five()",
        "G.t", 4),
    "#4030 deep: lam": (DEEP, "var t = 0\nfor k in range(3011) { var q = k % 5\n    val f = func(x: Int) -> Int { return x + q }\n    q += 2\n    t = (t * 3 + f(k % 3) + f(f(1))) % 1000 }",
        "t", 445),
    "#4030 deep: lam writes": (DEEP, "var t = 0\nvar q = 0\nfor k in range(3011) { val f = func(x: Int) { q = (q + x) % 77 }\n    f(k)\n    f(2)\n    t = (t * 3 + q) % 1000 }",
        "t", 539),
    "#4030 deep: lam obj": (DEEP, "var t = 0\nvar a = Acc()\nfor k in range(3011) { val f = func(x: Int) -> Int { a.add(x)\n        return a.t }\n    t = (t * 3 + f(k)) % 1000 }",
        "t", 894),
    "#4030 deep: fixed swap": (DEEP, "var a: [Int; 4] = [9, 8, 7, 6]\nfor k in range(3011) { val b = a\n    a = F4\n    F4 = b\n    a[k % 4] = k % 10 }",
        "a[0] * 1000 + a[1] * 100 + F4[2] * 10 + F4[3]", 8277),
    "#4030 deep: named init two": (DEEP, "val a = St.twice(3)\nval b = St.twice(a.n)",
        "a.n * 100 + b.n", 612),
    "#4030 deep: fixed later": (DEEP, "val b = F4\nF4[2] = 50\nval c = F4",
        "b[2] * 100 + c[2] + b[1]", 352),
    "#4030 deep: bool xor": (DEEP, "var b: UInt8 = 200\nvar t = 0\nfor k in range(3011) { b = (b << 1) ^ (b >> 3) ^ 5\n    t = (t * 3 + Int(b)) % 1000 }",
        "t", 760),
    "#4030 compound: elem add": (DEEP + 'func fx() -> Int { GL[1] = GL[1] * 2 + 3\n    return 1 }\n', "GL[1] += fx()",
        "GL[1]", 3),
    "#4030 compound: elem add loop": (DEEP + 'func fx() -> Int { GL[1] = (GL[1] * 2 + 3) % 500\n    return 1 }\n', "for k in range(3011) { GL[k % 3] += fx()\n    GL[1] = GL[1] % 700 }",
        "GL[1]", 222),
    "#4030 compound: rows add loop": (DEEP + 'func fx() -> Int { AL[1].t = (AL[1].t * 2 + 3) % 500\n    return 1 }\n', "for k in range(3011) { AL[k % 3].t += fx()\n    AL[1].t = AL[1].t % 700 }",
        "AL[1].t", 466),
    "#4030 top: top sum": (DEEP, "for k in range(40) { GM.put(k % 7, k) }\nvar n = 0\nfor (a, b) in GM { n += a * b }",
        "n", 749),
    "#4030 top: top keys": (DEEP, "for k in range(40) { GM.put(k % 7, k) }\nvar n = 0\nfor a in GM.keys() { n -= a }",
        "n", -21),
    "#4030 top: top name": (DEEP, "for k in range(40) { GM.put(k % 7, k) }\nfor a in GM.values() { N += a }",
        "N", 252),
    "#4030 top: top long": (DEEP, "for k in range(400) { GM.put(k, k) }\nvar n = 0\nfor (a, b) in GM { n += a * b }",
        "n", 21253400),
    "#4030 own local": (COUNTED, "var t = 0\nvar xs = [0, 0, 0, 0]\nfor k in range(3000) { xs[own(1)] += 1\n    t = (t * 3 + own(k)) % 1000 }",
        "t * 10 + xs[3]", 3000),
    # An element of a fixed-length array is written by another name while a
    # loop goes over the array, which has it as it was.
    "#4030 fixed: var number is an element": (LENT_ELEMENT, "val z = by_name(FA[2])", "z", 1933),
    "#4030 fixed: var number is an element, forEach": (LENT_ELEMENT, "val z = by_name_each(FA[2])", "z", 1933),
    "#4030 fixed: var number and var array": (LENT_ELEMENT, "val z = both(FA[2], FA)", "z", 525),
    "#4030 fixed: var number and var array of main": (LENT_ELEMENT, "var a: [Int; 4] = [1, 2, 3, 4]\nval z = both(a[2], a)", "z", 525),
    "#4030 fixed: field of an element of a global": (LENT_ELEMENT, "var q = 0\nfor x in OB { OB[2].n = 50\n    q = q * 7 + x.n }", "q", 66),
    "#4030 fixed: field of an element of an object": (LENT_ELEMENT, "var q = 0\nfor x in OH.o { OH.o[2].n = 50\n    q = q * 7 + x.n }", "q", 66),
    "#4030 fixed: field of an element behind a handle": (LENT_ELEMENT, "var q = 0\nfor x in HS.o { HS.o[2].n = 50\n    q = q * 7 + x.n }", "q", 66),
    "#4030 fixed: row of a global": (LENT_ELEMENT, "var q = 0\nfor x in RW { RW[1][0] = 50\n    q = q * 7 + x[0] }", "q", 10),
    "#4030 own local two": (COUNTED, "var t = 0\nfor k in range(3000) { t = (t * 3 + own(k)) % 1000 }",
        "t", 0),
    "call in a compound target": (NEXT, "for k in range(9011) { next().n += 1 }",
        "calls", 9011),
    "call in a target": (NEXT, "for k in range(9011) { next().n = calls }",
        "calls * 2 + one.n", 27032),
    "call in a made target": (KEEP, "for k in range(9011) { Keep(one, bump()).h.n += 1 }",
        "calls", 9011),
    "call in a compound index": (AT, "for k in range(9011) { xs[at()] += 1 }",
        "calls + xs[0]", 12014),
    "function that is not read, in an index": (UNREAD, "val xs = [1, 2, 3]\nvar t = 0\nfor k in range(9011) { t = xs[at(k)] }",
        "calls", 9011),
    "function that is not read, in a row": (UNREAD, "val xs = [[1], [2, 3], [3]]\nvar t = 0\nfor k in range(9011) { t = xs[at(k)].len() }",
        "calls", 9011),
    "#4030 entries: for kv": (CARRY, "GM.put(1, 2)\nGM.put(2, 5)\nvar t = 0\nfor j in range(3011) { GM.put(j % 5, j % 11)\n    for (k, v) in GM { t = (t + k * v) % 1000 } }",
        "t", 232),
    "#4030 entries: keys": (CARRY, "GM.put(1, 2)\nvar t = 0\nfor j in range(3011) { GM.put(j % 5, j % 11)\n    for k in GM.keys() { t = (t + k) % 1000 } }",
        "t", 81),
    "#4030 kind: drop": (KINDS, "var t = 0\nfor k in range(3011) { val d = Dg(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t", 943),
    "#4030 kind: copy": (KINDS, "var t = 0\nfor k in range(3011) { val d = Cp(k % 7)\n    val e = d\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t", 825),
    "#4030 kind: fn field": (KINDS, "var t = 0\nval d = Fn(dbl)\nfor k in range(9011) { t = (t * 3 + d.f(k)) % 1000 }",
        "t", 562),
    "#4030 once: fnf": (KINDS, "val d = Fn(dbl)",
        "d.f(4)", 8),
    "#4030 deep: lrec": (DEEP, "var t = 0\nfor k in range(3011) { val hs = lrec(k % 4)\n    hs[0].add(1)\n    t = (t * 3 + hs.len()) % 1000 }",
        "t * 1000 + GS.t", 930011),
    "#4030 deep: hrec": (DEEP, "var t = 0\nfor k in range(3011) { hrec(k % 4).add(1) }",
        "GS.t", 11),
    "#4030 deep: stage fixed": (DEEP, "var t = 0\nfor k in range(3011) { t = (t * 3 + F4.map(func(x: Int) -> Int { F4[(x + 1) % 4] = (x + k) % 6\n        return x }).sum()) % 1000 }",
        "t", 83),
    "#4030 deep: map made handle": (DEEP, "for k in range(3011) { val h = shared Acc()\n    h.add(k)\n    MH.put(k % 3, h) }",
        "MH.get(1).t", 10),
    "#4030 deep: idx wrote": (DEEP, "var xs = [0, 0, 0]\nfor k in range(3011) { xs[bump() % 3] = (xs[(k + 1) % 3] + k) % 100 }",
        "xs[0] * 10000 + xs[1] * 100 + xs[2]", 151822),
    "#4030 deep: list maps": (DEEP, "var t = 0\nfor k in range(3011) { MS[k % 2].put(k % 5, k % 100)\n    for m in MS { t = (t * 3 + m.len()) % 1000 } }",
        "t", 215),
    "#4030 deep: fixed forEach": (DEEP, "var q = 0\nF4.forEach(func(x: Int) { F4[3] = 50\n    q += x })",
        "q", 10),
    "#4030 deep: view fixed": (DEEP, "val v = F4.view_mut()\nvar q = 0\nfor x in v { v[3] = 50\n    q += x }",
        "q", 56),
    "#4030 top: top global": (DEEP, "for k in range(40) { GM.put(k % 7, k) }\nfor a in GM.values() { G.t += 1 }",
        "G.t", 7),
    "#4030 index once": (COUNTED, "var xs = [0, 0, 0, 0]\nfor k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    xs[f()] += 1 }",
        "xs[1] + xs[2] * 10000", 3000),
    "#4030 index once, field": (COUNTED, "for k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    AL[f()].t += 1 }",
        "AL[1].t + AL[2].t * 10000", 3000),
    "#4030 index once, stage": (COUNTED, "var xs = [0, 0, 0, 0]\nfor k in range(3000) { var n = 0\n    xs[[1].map(func(x: Int) -> Int { n += x\n        return n }).sum()] += 1 }",
        "xs[1] + xs[2] * 10000", 3000),
    "#4030 row then value": (COUNTED, "var xs = [[0], [0]]\nfor k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    xs[n].push(f()) }",
        "xs[0].len() + xs[1].len() * 10000", 13001),
    "#4030 row then value, global": (COUNTED, "var xs = [[0], [0]]\nfor k in range(3000) { N = 0\n    xs[N].push(bump() % 2) }",
        "xs[0].len() + xs[1].len() * 10000", 13001),
    "#4030 row contains": (COUNTED, "var c = 0\nvar xs = [[1], [0]]\nfor k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    if xs[n].contains(f()) { c += 1 } }",
        "c", 3000),
    "#4030 map then key": (COUNTED, "for k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    MS[n % 2].put(f(), k) }",
        "MS[0].len() + MS[1].len() * 100", 1),
    "#4030 map then has": (COUNTED, "MS[0].put(1, 1)\nvar c = 0\nfor k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    if MS[n % 2].has(f()) { c += 1 } }",
        "c", 3000),
    "#4030 slice": (COUNTED, "var c = 0\nvar xs = [[1, 2], [5, 6]]\nfor k in range(3000) { var n = 0\n    val f = func() -> Int { n += 1\n        return n }\n    c += xs[n][0..f()].sum() }",
        "c", 3000),
}

# Not followed (see docs/dev/BORROW-CHECK.md).
GAPS = {
    "#4030 compound: bump index": (CARRY, "var xs = [0, 0, 0]\nfor k in range(9011) { xs[N % 3] += bump() % 9 }",
        "xs[0] * 1000 + xs[1]", 36072037),
    "#4030 kind: iface": (KINDS, "var t = 0\nfor k in range(9011) { val d = Sh(Sq(k % 7))\n    t = (t * 3 + d.s.area()) % 1000 }",
        "t", 646),
}

# Nor are these, in which a number that was there before must not be believed.
UNTOLD = {
    "in an element of unknown index, a field": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n = 100",
        "GP[3].n", 100),
    "in an element of unknown index, a field added to": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n += 100",
        "GP[3].n", 104),
    "in an element of unknown index, a method": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].add(5)",
        "GP[3].n", 9),
    "in an element of unknown index, lent to a `var`": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nhundred(GP[k])",
        "GP[3].n", 100),
    "in an element of unknown index, a field, then a loop": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n = 100\nvar t = 0\nfor p in GP { t += p.n }",
        "t", 106),
    "in an element of unknown index, a field, then a copy": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n = 100\nval c = GP.copy()",
        "c[3].n", 100),
    "in an element of unknown index, a field after a long loop": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nfor j in range(9000) { GP[j % 4].n = j }\nGP[k].n = 100",
        "GP[3].n", 100),
    "in an element of unknown index, a row": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k][0] = 100",
        "GR[3][0]", 100),
    "in an element of unknown index, a row pushed to": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k].push(9)",
        "GR[3].len()", 3),
    "in an element of unknown index, a row summed": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k][0] = 100",
        "GR[3].sum()", 108),
    "in an element of unknown index, a row cleared": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k].clear()\nGR[3].push(1)",
        "GR[k].len()", 1),
    "in an element of unknown index, a row known, then not": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[3][1] = 6\nGR[k][1] = 5",
        "GR[3][1]", 5),
    "in an element of unknown index, a row not known, then known": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k][1] = 6\nGR[3][1] = 5",
        "GR[k][1]", 5),
    "in an element of unknown index, a fixed array": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGF[k].n = 100",
        "GF[3].n", 100),
    "in an element of unknown index, a row in a shared object": (ROWS, "var v = 3.7\nval k = Int(v * 1.0) & 3\nGH.rows[k].push(1)",
        "GH.rows[3].len()", 3),
    "unknown index, read elem": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100",
        "l9[3]", 100),
    "unknown index, contains old": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nvar t = 0\nif l9.contains(4) { t = 1 }",
        "t", 0),
    "unknown index, contains new": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nvar t = 0\nif l9.contains(100) { t = 1 }",
        "t", 1),
    "unknown index, sort": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nl9.sort()",
        "l9[4]", 100),
    "unknown index, reverse": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nl9.reverse()",
        "l9[1]", 100),
    "unknown index, pop": (INDEX, "var v2 = 3.7\nl9[(Int(v2 * 1.0) & 3) + 1] = 100\nval p = l9.pop()",
        "p", 100),
    "unknown index, remove": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval p = l9.remove(3)",
        "p", 100),
    "unknown index, insert": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nl9.insert(0, 4)",
        "l9[4]", 100),
    "unknown index, for": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nvar t = 0\nfor x in l9 { t += x }",
        "t", 111),
    "unknown index, long for": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nvar t = 0\nfor k in range(9000) { t = (t + l9[k % 5]) % 1000 }",
        "t", 800),
    "unknown index, long for in": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nvar t = 0\nfor k in range(9000) { for x in l9 { t = (t + x) % 1000 } }",
        "t", 0),
    "unknown index, map": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.map(func(x: Int) -> Int { return x + 1 })",
        "ys[3]", 101),
    "unknown index, filter": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.filter(func(x: Int) -> Bool { return x > 3 })",
        "ys[0]", 100),
    "unknown index, reduce": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval y = l9.reduce(0, func(a: Int, x: Int) -> Int { return a + x })",
        "y", 111),
    "unknown index, copy": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.copy()",
        "ys[3]", 100),
    "unknown index, copy sum": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.copy()",
        "ys.sum()", 111),
    "unknown index, slice": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9[1..5]",
        "ys[2]", 100),
    "unknown index, view": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.view()",
        "ys[3]", 100),
    "unknown index, view sum": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nval ys = l9.view()\nvar t = 0\nfor x in ys { t += x }",
        "t", 111),
    "unknown index, field": (INDEX, "var v2 = 3.7\nGB.xs[Int(v2 * 1.0) & 3] = 100",
        "GB.xs.sum()", 106),
    "unknown index, field two": (INDEX, "var v2 = 3.7\nval h = GB\nh.xs[Int(v2 * 1.0) & 3] = 100",
        "GB.xs.sum()", 106),
    "unknown index, map val": (INDEX, "var v2 = 3.7\nGM.put(3, 5)\nGM.put(Int(v2 * 1.0) & 3, 7)",
        "GM.get(3) + GM.len()", 8),
    "unknown index, map vals": (INDEX, "var v2 = 3.7\nGM.put(3, 5)\nGM.put(Int(v2 * 1.0) & 3, 7)\nvar t = 0\nfor v in GM.values() { t += v }",
        "t", 7),
    "unknown index, map remove": (INDEX, "var v2 = 3.7\nGM.put(3, 5)\nGM.put(2, 5)\nGM.remove(Int(v2 * 1.0) & 3)",
        "GM.len()", 1),
    "unknown index, grow": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 100\nl9.push(3)",
        "l9.sum()", 114),
    "unknown index, long write": (LISTS, "for k in range(300) { X.push(k) }\nvar v2 = 3.7\nX[Int(v2 * 1.0) & 3] = 1000",
        "X.sum()", 45847),
    "unknown index, asked before": (INDEX, "var v2 = 3.7\nval a = l9[Int(v2 * 1.0) & 3]\nl9[3] = 9\nval b = l9[Int(v2 * 1.0) & 3]\nvar t = 0\nif a == b { t = 1 }",
        "t", 0),
    "unknown index, asked after": (INDEX, "var v2 = 3.7\nl9[Int(v2 * 1.0) & 3] = 7\nl9[3] = 9\nval b = l9[Int(v2 * 1.0) & 3]",
        "b", 9),
    "unknown index, read then written": (INDEX, "var v2 = 3.7\nval a = l9[3]\nl9[Int(v2 * 1.0) & 3] = 7",
        "l9[3] * 10 + a", 74),
    "unknown index, copied before": (INDEX, "var v2 = 3.7\nval ys = l9.copy()\nl9[Int(v2 * 1.0) & 3] = 7",
        "ys[3] * 10 + l9[3]", 47),
    "unknown index, handles": (BEFORE, "var v2 = 3.7\na.add(3)\nhs[Int(v2 * 1.0) & 1] = a\nhs[1].add(4)",
        "b.t * 10 + a.t", 7),
    "a number of an object, then of a row": (INC, "var t = 0\nfor k in range(9011) {\n    var v = Page()\n    inc(v.n)\n    var rows: [[Int; 2]; 2] = [[1, 2], [3, 4]]\n    for r in rows {\n        inc(rows[1][0])\n        t = t + r[0]\n    }\n}",
        "t", 36044),
    "nine parts of a tuple": (NINE, "var t = 0\nfor k in range(9011) {\n    nine(k)\n    t += 1\n}",
        "t", 9011),
    # The language does not say in which order a loop goes over a map.
    "#4030 deep: sum alias": (DEEP, "for k in range(3011) { GM.put(k % 5, k % 9)\n    addto(G.t, GM)\n    G.t = G.t % 1000 }",
        "G.t", 470),
    "#4030 deep: sum order": (DEEP, "var n = 0\nfor k in range(3011) { GM.put(k % 5, k % 9)\n    for (a, b) in GM { if n < 100 { n += b } }\n    n = n % 101 }",
        "n", 100),
    "#4030 top: top last": (DEEP, "for k in range(40) { GM.put(k % 7, k) }\nvar n = 0\nfor (a, b) in GM { n = b }",
        "n", 35),
    # What a condition that is not known leaves is not known either.
    "#4030 lost handle": (COUNTED, "MH.put(1, GA)\nfor k in range(9000) { MH.get(1).t += 1\n    if k > 8000 { if uf(k) == 3 { MH.put(1, GB2) } } }",
        "GB2.t", 998),
    "#4030 lost handle in object": (COUNTED, "MP.put(1, Pr(GA, 2))\nfor k in range(9000) { MP.get(1).h.t += 1\n    if k > 8000 { if uf(k) == 3 { MP.put(1, Pr(GB2, 2)) } } }",
        "GB2.t", 998),
}

# What a turn does under the lock, and what it reads then: the same in every
# turn, so that none meets another when it is another number.
IN_TURN = {
    "a number, not known": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGN[k] = 5", "GN[3]", 5),
    "a number, known and then not": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGN[3] = 6\nGN[k] = 5", "GN[3]", 5),
    "a number, not known and then known": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGN[k] = 6\nGN[3] = 5", "GN[k]", 5),
    "a sum": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGN[0] = 1\nGN[1] = 1\nGN[2] = 1\nGN[3] = 1\nGN[k] = 5", "GN.sum()", 8),
    "a field": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n = 5", "GP[3].n", 5),
    "a field, known and then not": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGP[3].n = 6\nGP[k].n = 5", "GP[3].n", 5),
    "a field, not known and then known": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGP[k].n = 6\nGP[3].n = 5", "GP[k].n", 5),
    "a field, in a function": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGP[3].n = 6\nhundred(GP[k])", "GP[3].n", 100),
    "a row": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGR[3][1] = 6\nGR[k][1] = 5", "GR[3][1]", 5),
    "a row that is cleared": ("val v = 3.7\nval k = Int(v * 1.0) & 3\nGR[k].clear()\nGR[3].push(1)", "GR[k].len()", 1),
}


def program(decls, turn, code):
    lines = "".join("    " + line + "\n" for line in code.split("\n"))
    return HEAD + decls + "\nfunc turn(i: Int) {\n" + turn + "}\nfunc main() {\n" + lines + "    for i in range(8) parallel { turn(i) }\n}\n"


def twin(shape, race, equal="=="):
    decls, code, number, comes_to = shape
    turn = "    if COUNT.get() == 1 { put(pages[%s]) } else { put(pages[%s]) }\n" % (("i % 2", "i") if race else ("i", "i % 2"))
    return program(decls, turn, code + "\nif (%s) %s %s { COUNT.set(1) }" % (number, equal, comes_to))


def in_turn(shape):
    code, number, comes_to = shape
    task = "func task() -> Int {\n    val g = LOCK.lock()\n" + "".join("    " + line + "\n" for line in code.split("\n")) + "    return %s\n}\n" % number
    turn = "    if task() != %s { put(pages[i %% 2]) } else { put(pages[i]) }\n" % comes_to
    return program(ROWS + "var GN = [1, 2, 3, 4]\nval LOCK = Mutex(0)\n" + task, turn, 'println("{task()}")')


def turn_of(ironc, name, shape):
    """Another number is not believed."""
    with tempfile.TemporaryDirectory() as folder:
        code, text = check(ironc, folder, "turn", in_turn(shape))
    return ["%s, in a turn: another number is believed:\n%s" % (name, text[:1500])] if code != 0 else []


def run(command, seconds=120):
    done = subprocess.run(command, capture_output=True, text=True, timeout=seconds, errors="replace")
    return done.returncode, done.stdout + done.stderr


def check(ironc, folder, name, text):
    path = os.path.join(folder, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    return run([ironc, "check", "--borrow-check=off", path])


def shape_of(ironc, name, shape, gap, runs):
    """What is wrong with the shape; []."""
    wrong = []
    with tempfile.TemporaryDirectory() as folder:
        code, text = check(ironc, folder, "own", twin(shape, False))
        if code != 0:
            wrong.append("%s: the correct program is refused:\n%s" % (name, text[:1500]))
        code, text = check(ironc, folder, "race", twin(shape, True))
        if gap and code == 0:
            pass
        elif gap:
            wrong.append("%s: is told now: move it to SHAPES" % name)
        elif code == 0 or "E0380" not in text:
            wrong.append("%s: the race is accepted or refused for something else:\n%s" % (name, text[:1500]))
        code, text = check(ironc, folder, "other", twin(shape, True, "!="))
        if code != 0:
            wrong.append("%s: another number is believed:\n%s" % (name, text[:1500]))
        if runs:
            decls, body, number, comes_to = shape
            path = os.path.join(folder, "run.iron")
            with open(path, "w") as f:
                f.write(program(decls, "    put(pages[i])\n", body + '\nprintln("COMES TO {%s}")' % number))
            code, text = run([ironc, "build", "--borrow-check=off", path, "-o", os.path.join(folder, "run")])
            if code == 0:
                code, text = run([os.path.join(folder, "run")])
            if code != 0 or "COMES TO %s\n" % comes_to not in text:
                wrong.append("%s: does not come to %s:\n%s" % (name, comes_to, text[-600:]))
    return wrong


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--only", default="")
    ap.add_argument("--run", action="store_true")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    shapes = [(n, s, False) for n, s in SHAPES.items()] + [(n, s, True) for n, s in [*GAPS.items(), *UNTOLD.items()]]
    shapes = [s for s in shapes if re.search(args.only, s[0])]
    wrong = []
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for found in pool.map(lambda s: shape_of(ironc, *s, args.run), shapes):
            wrong += found
    turns = [(n, s) for n, s in IN_TURN.items() if re.search(args.only, n)]
    for n, s in turns:
        wrong += turn_of(ironc, n, s)
    for w in wrong:
        print(w)
    gaps = sum(1 for s in shapes if s[2])
    if wrong or not (shapes or turns):
        print("long_loop_matrix FAILED: %d wrong of %d shapes" % (len(wrong), len(shapes) + len(turns)))
        return 1
    print("long_loop_matrix OK: %d shapes told, %d not, %d in a turn" % (len(shapes) - gaps, gaps, len(turns)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
