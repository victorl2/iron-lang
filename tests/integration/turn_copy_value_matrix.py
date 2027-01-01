#!/usr/bin/env python3
"""The `copy` blocks that the values of a turn run (#4044).

A build without the checker follows the turns of a parallel `for` with the
values they have, and a `copy` block runs where a value that has it is copied.
Whether a spelling copies is not written down, it is counted: each of SHAPES
runs once, and the number its blocks counted says what is expected of two
loops, in which the block writes the page with the number of the value:

    own    each turn has values of its own: accepted
    race   two turns have one: refused with E0380 when the shape copies

In SAME all turns copy a value that a global or a function has: `own` is a
race too. The race of a shape in LEFT is accepted: it is not followed.
Those in REFUSED copy nothing and are refused all the same (#4073): a known
false refusal, and the matrix fails when one is accepted again.

OWN are correct loops where only some turns, or one after the other, copy a
value with such a block, and RACES the same with two turns that meet. In
MAIN_OWN and MAIN_RACES `main` filled a table with objects as its keys.

Usage: turn_copy_value_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PAGES = 240   # turns have 16 numbers each, and globals those from 200 on

HEAD = '''func see(n: Int) { }
func f(n: Int) -> Int {
    return n * 0
}
object Cp {
    var k: Int
    init(k: Int) { self.k = k }
    copy { ev(self.k) }
}
object Wr {
    var a: Cp
    var b: Cp
    init(a: Int, b: Int) {
        self.a = Cp(a)
        self.b = Cp(b)
    }
    copy { }
    readonly func sum() -> Int { return self.a.k + self.b.k }
    func bump() { self.a.k = 5 }
}
object Pl {
    val c: Cp
    val n: Int
}
object P2 {
    val n: Int
    val c: Cp
}
enum E {
    A(Cp, Int),
    B(Cp),
    C
}
interface Sh { readonly func side() -> Int }
object Q impl Sh {
    var k: Int
    init(k: Int) { self.k = k }
    copy { ev(self.k) }
    readonly func side() -> Int { return self.k }
}
object A impl Sh {
    var k: Int
    init(k: Int) { self.k = k }
    copy { ev(self.k) }
    readonly func side() -> Int { return self.k }
}
func mc(k: Int) -> Cp { return Cp(k) }
func par(x: Cp) -> Int { return x.k }
func give(x: Cp) -> Cp { return x }
func giveo(x: Cp?) -> Cp? { return x }
val GC = Cp(201)
val GL = [Cp(201), Cp(202)]
object Ky impl Hashable {
    var k: Int
    init(k: Int) { self.k = k }
    copy { ev(self.k) }
    pure func hash() -> Int { return self.k }
    pure func equals(o: Hashable) -> Bool {
        return o.hash() == self.hash()
    }
}
object Hl {
    var xs: [Cp]
    init(xs: [Cp]) { self.xs = xs.copy() }
}
object Bx[T] {
    val v: T
}
func lretf() -> Cp {
    val w = Wr(201, 202)
    return w.a
}
func lrete() -> Cp {
    val w = [Cp(201)]
    return w[0]
}
func gret() -> Cp { return GC }
func gret2() -> Cp { return GL[1] }
func lpr(xs: [Cp]) -> Cp {
    for x in xs { return x }
    return Cp(205)
}
func mret(e: E) -> Cp {
    match e {
        E.B(x) -> { return x }
        else -> { return Cp(205) }
    }
}
func oret(c: Cp?) -> Cp {
    if c != null { return c }
    return Cp(205)
}
func sd(x: Sh) -> Int { return x.side() }
func tp(x: (Cp, Int)) -> Int { return 1 }
func ep(x: E) -> Int { return 1 }
func op(x: Cp?) -> Int { return 1 }
func lp(x: [Cp]) -> Int { return x.len() }
func wp(x: Wr) -> Int { return x.a.k }
func gr(xs: [Cp]) -> Cp? { return xs.get(0) }
func yes(x: Cp) -> Bool { return true }
func mkl() -> [Cp] { return [Cp(201), Cp(202)] }
func par2(x: Cp, n: Int) -> Int { return n }
enum T { Leaf(Cp), Node(T, T) }
enum R { L([Cp]), O(Cp?), S(Sh) }
enum R2 { P([Cp]?), Q }
func app(f: func() -> Int) -> Int { return f() }
object Dp {
    val p: Pl
}
func mpl(c: Cp) -> Pl { return Pl(Cp(c.k), 0) }
func mrc(c: Cp) -> shared Pl { return shared Pl(Cp(c.k), 0) }
func mhl(xs: [Cp]) -> Hl { return Hl(xs) }
func rfn(k: Int) -> Cp { return mpl(Cp(201)).c }
func gl(x: [Cp]) -> [Cp] { return x.copy() }
'''

# (`n` is the first number of the turn)
SHAPES = {
    "pos f after": "val c = Cp(n + 1)\nval p = Pl(c, f(2))",
    "pos f before": "val c = Cp(n + 1)\nval p = P2(f(2), c)",
    "list lit": "val c = Cp(n + 1)\nval d = Cp(n + 2)\nval xs = [c, mc(f(3)), d]",
    "tuple": "val c = Cp(n + 1)\nval t = (c, f(2))",
    "tuple2": "val c = Cp(n + 1)\nval t = (f(2), c)",
    "enum": "val c = Cp(n + 1)\nval t = E.A(c, f(2))",
    "insert": "val c = Cp(n + 1)\nvar xs: [Cp] = []\nxs.insert(f(2), c)",
    "set": "val c = Cp(n + 1)\nvar xs = [Cp(n + 3)]\nxs.set(f(2), c)",
    "assign idx": "val c = Cp(n + 1)\nvar xs = [Cp(n + 3)]\nxs[f(2)] = c",
    "map put": "val c = Cp(n + 1)\nvar m: Map[Int, Cp] = Map()\nm.put(f(2), c)",
    "wrap": "val w = Wr(n + 1, n + 2)\nval v = w",
    "wrap copy": "val w = Wr(n + 1, n + 2)\nval v = w.copy()",
    "wrap list": "val w = [Wr(n + 1, n + 2), Wr(n + 3, n + 4)]\nval v = w.copy()",
    "list copy": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.copy()",
    "slice": "val xs = [Cp(n + 1), Cp(n + 2), Cp(n + 3)]\nval ys = xs[1..3]",
    "get": "val xs = [Cp(n + 1), Cp(n + 2)]\nval y = xs.get(1)",
    "get temp": "val y = [Cp(n + 1), Cp(n + 2)].get(1)",
    "get used": "val xs = [Cp(n + 1), Cp(n + 2)]\nval y = xs.get(1) == null",
    "get arg": "val xs = [Cp(n + 1)]\nval g = op(xs.get(0))",
    "get stmt": "val xs = [Cp(n + 1), Cp(n + 2)]\nxs.get(1)",
    "get if": "val xs = [Cp(n + 1), Cp(n + 2)]\nval g = xs.get(1)\nif g != null { see(0) }",
    "get_or": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.get_or(1, Cp(n + 2))",
    "get_or miss": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.get_or(2, Cp(n + 2))",
    "map get": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.get(1)",
    "map get part": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.get(1).k",
    "map get arg": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = par(m.get(1))",
    "map find": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.find(1)",
    "map values": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.values()",
    "map for": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nfor (k, v) in m { see(0) }",
    "map for used": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nfor (k, v) in m { see(0) }",
    "map copy": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval w = m.copy()",
    "map put copy": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval c = Cp(n + 2)\nm.put(1, c)",
    "opt val": "val o: Cp? = Cp(n + 1)\nval p = o",
    "opt none": "val o: Cp? = null\nval p = o",
    "opt narrow": "val o: Cp? = Cp(n + 1)\nif o != null { val p = o }",
    "opt copy": "val o: Cp? = Cp(n + 1)\nval p = o.copy()",
    "opt param": "val o: Cp? = Cp(n + 1)\nval p = giveo(o)",
    "enum val": "val e = E.B(Cp(n + 1))\nval f = e",
    "enum copy": "val e = E.B(Cp(n + 1))\nval f = e.copy()",
    "enum other": "val e = E.C\nval f = e",
    "list none": "val xs: [Cp] = []\nval p = xs.copy()",
    "list none for": "val xs: [Cp] = []\nfor x in xs { val q = x }",
    "match unused": "val e = E.B(Cp(n + 1))\nmatch e {\n    E.B(x) -> { see(0) }\n    E.A(x, y) -> { see(0) }\n    E.C -> { }\n}",
    "match used": "val e = E.B(Cp(n + 1))\nmatch e {\n    E.B(x) -> { see(0) }\n    E.A(x, y) -> { see(0) }\n    E.C -> { }\n}",
    "match val": "val e = E.B(Cp(n + 1))\nmatch e {\n    E.B(x) -> {\n        see(0)\n        val y = x\n    }\n    else -> { }\n}",
    "match temp": "match E.B(Cp(n + 1)) {\n    E.B(x) -> { see(0) }\n    else -> { }\n}",
    "match wild": "val e = E.B(Cp(n + 1))\nmatch e {\n    E.B(_) -> { see(0) }\n    else -> { }\n}",
    "iface copy": "val s: Sh = Q(n + 1)\nval d = s.copy()",
    "iface match": "val s: Sh = Q(n + 1)\nmatch s {\n    Q(x) -> { see(0) }\n    else -> { }\n}",
    "iface list copy": "val xs: [Sh] = [Q(n + 1), A(n + 1), Q(n + 2)]\nval ys = xs.copy()",
    "iface for": "val xs: [Sh] = [Q(n + 1), A(n + 1), Q(n + 2)]\nfor x in xs { see(0) }",
    "filter": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.filter(func(x: Cp) -> Bool {\n    see(0)\n    return x.k % 16 == 2\n})",
    "filter none": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.filter(func(x: Cp) -> Bool { return x.k % 16 == 3 })",
    "map stage": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.map(func(x: Cp) -> Int { return x.k })",
    "map stage give": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.map(func(x: Cp) -> Cp { return x })",
    "reduce": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.reduce(Cp(n + 3), func(a: Cp, x: Cp) -> Cp { return x })",
    "foreach": "val xs = [Cp(n + 1), Cp(n + 2)]\nxs.forEach(func(x: Cp) { see(0) })",
    "for": "val xs = [Cp(n + 1), Cp(n + 2)]\nfor x in xs { see(0) }",
    "for val": "val xs = [Cp(n + 1), Cp(n + 2)]\nfor x in xs {\n    see(0)\n    val y = x\n}",
    "for var": "val xs = [Cp(n + 1), Cp(n + 2)]\nfor x in xs { var y = x }",
    "destruct": "val t = (Cp(n + 1), Cp(n + 2))\nval (p, q) = t",
    "destruct temp": "val c = Cp(n + 1)\nval (p, q) = (c, Cp(n + 2))",
    "ret param": "val c = Cp(n + 1)\nval d = give(c)",
    "ret temp": "val d = give(Cp(n + 1))",
    "arg temp": "val d = par(Cp(n + 1))",
    "nested arg": "val c = Cp(n + 1)\nval d = par(give(c))",
    "call list copy": "val xs = [Cp(n + 1)]\nval d = gl(xs)",
    "capture": "val c = Cp(n + 1)\nval g = func() -> Int { return c.k }\nsee(0)",
    "capture opt": "val c: Cp? = Cp(n + 1)\nval g = func() -> Bool { return c != null }\nsee(0)",
    "capture var": "var c = Cp(n + 1)\nval g = func() -> Int { return c.k }\nsee(0)",
    "spawn": "val c = Cp(n + 1)\nval h = spawn(\"t\") { return c.k }\nval z = await h\nsee(0)",
    "spawn opt": "val c: Cp? = Cp(n + 1)\nval h = spawn(\"t\") { return c != null }\nval z = await h\nsee(0)",
    "fixed": "val c = Cp(n + 1)\nval a: [Cp; 2] = [c, Cp(n + 2)]\nsee(0)\nval b = a",
    "fixed for": "val a: [Cp; 2] = [Cp(n + 1), Cp(n + 2)]\nfor x in a { see(0) }",
    "elem tern": "val xs = [Cp(n + 1), Cp(n + 2)]\nval y = xs[1]",
    "elem of temp": "val y = [Cp(n + 1), Cp(n + 2)][1]",
    "elem of temp part": "val y = [Cp(n + 1), Cp(n + 2)][1].k",
    "field of temp": "val y = Wr(n + 1, n + 2).a",
    "copy list pushes": "var xs = [Cp(n + 1)]\nxs.push(xs[0])",
    "last pop": "var xs = [Cp(n + 1)]\nval z = xs.pop()",
    "remove": "var xs = [Cp(n + 1), Cp(n + 2)]\nval z = xs.remove(0)",
    "rc": "val c = Cp(n + 1)\nval h = shared c",
    "paren": "val c = Cp(n + 1)\nval d = (c)",
    "if expr dead": "val c = Cp(n + 1)\nvar d = c\nd = Cp(n + 2)",
    "dead twice": "val c = Cp(n + 1)\nvar d = c\nd = c",
    "mutex": "val c = Cp(n + 1)\nval m = Mutex(c)\nsee(0)\nval z = m.lock().get()",
    "mutex set": "val c = Cp(n + 1)\nval m = Mutex(Cp(n + 2))\nm.lock().set(c)",
    "chan": "val c = Cp(n + 1)\nval ch = Channel[Cp](2)\nch.send(c)\nsee(0)\nval z = ch.recv()",
    "self assign": "var c = Cp(n + 1)\nc = c",
    "default field": "val w = Wr(n + 1, n + 2)\nval a = w.a",
    "lret field": "val d = lretf()",
    "lret elem": "val d = lrete()",
    "gret": "val d = gret()",
    "gret2": "val d = gret2()",
    "loop ret": "val d = lpr([Cp(n + 1), Cp(n + 2)])",
    "match ret": "val d = mret(E.B(Cp(n + 1)))",
    "opt narrow ret": "val d = oret(Cp(n + 1))",
    "iface wrap": "val c = Q(n + 1)\nval s: Sh = c",
    "iface push": "val c = Q(n + 1)\nvar xs: [Sh] = []\nxs.push(c)",
    "iface arg": "val c = Q(n + 1)\nval d = sd(c)",
    "arg tuple": "val c = (Cp(n + 1), 2)\nval d = tp(c)",
    "arg enum": "val c = E.B(Cp(n + 1))\nval d = ep(c)",
    "arg opt": "val c: Cp? = Cp(n + 1)\nval d = op(c)",
    "arg list": "val c = [Cp(n + 1)]\nval d = lp(c)",
    "arg wrap": "val c = Wr(n + 1, n + 2)\nval d = wp(c)",
    "arg elem": "val c = [Cp(n + 1)]\nval d = par(c[0])",
    "arg field": "val c = Wr(n + 1, n + 2)\nval d = par(c.a)",
    "arg lambda": "val c = Cp(n + 1)\nval g = func(x: Cp) -> Int { return x.k }\nval d = g(c)",
    "reduce named": "val c = Cp(n + 3)\nval xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.reduce(c, func(a: Cp, x: Cp) -> Cp { return Cp(n + 5) })",
    "reduce empty": "val c = Cp(n + 3)\nval xs: [Cp] = []\nval ys = xs.reduce(c, func(a: Cp, x: Cp) -> Cp { return Cp(n + 5) })",
    "reduce keep": "val c = Cp(n + 3)\nval xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.reduce(c, func(a: Cp, x: Cp) -> Cp { return a })",
    "get_or named miss": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval c = Cp(n + 2)\nval g = m.get_or(2, c)",
    "get_or named hit": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval c = Cp(n + 2)\nval g = m.get_or(1, c)",
    "map get stmt": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nm.get(1)",
    "map find null": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.find(1) == null",
    "map find miss": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval g = m.find(2)",
    "list in get": "val xs = [Cp(n + 1)]\nval ys = [xs.get(0)]",
    "get ret": "val g = gr([Cp(n + 1)])",
    "get copy": "val xs = [Cp(n + 1)]\nval g = xs.get(0).copy()",
    "get assign": "val xs = [Cp(n + 1)]\nvar g: Cp? = null\ng = xs.get(0)",
    "key put": "val c = Ky(n + 1)\nvar m: Map[Ky, Int] = Map()\nm.put(c, 1)",
    "key get": "val c = Ky(n + 1)\nvar m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.get(c)",
    "key has": "val c = Ky(n + 1)\nvar m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.has(c)",
    "key keys": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.keys()",
    "key copy": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.copy()",
    "key for": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nfor (k, v) in m { see(0) }",
    "set add": "val c = Ky(n + 1)\nvar m: Set[Ky] = Set()\nm.add(c)",
    "set add twice": "val c = Ky(n + 1)\nvar m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nm.add(c)",
    "set has": "val c = Ky(n + 1)\nvar m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nval z = m.has(c)",
    "set for": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nfor x in m { see(0) }",
    "shared elem": "val xs = [shared Cp(n + 1)]\nval ys = xs.copy()",
    "method recv": "val w = Wr(n + 1, n + 2)\nval z = w.sum()",
    "method var recv": "var w = Wr(n + 1, n + 2)\nw.bump()",
    "method on elem": "val xs = [Wr(n + 1, n + 2)]\nval z = xs[0].sum()",
    "nested list": "val xs = [[Cp(n + 1)], [Cp(n + 2)]]\nval ys = xs.copy()",
    "obj w list copy": "val h = Hl([Cp(n + 1), Cp(n + 2)])\nval g = h.copy()",
    "obj w map copy": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval t = (m.copy(), 1)\nsee(0)\nval u = t.copy()",
    "fixed copy": "val a: [Cp; 2] = [Cp(n + 1), Cp(n + 2)]\nval b = a.copy()",
    "opt chain": "val o: Wr? = Wr(n + 1, n + 2)\nif o != null { val a = o.a }",
    "gbl name": "val a = GC",
    "gbl elem": "val a = GL[1]",
    "gbl copy": "val a = GL.copy()",
    "gbl for": "for x in GL { val y = x }",
    "elem temp call": "val y = mkl()[1]",
    "elem temp arg": "val y = par([Cp(n + 1), Cp(n + 2)][1])",
    "elem temp copy": "val y = [Cp(n + 1), Cp(n + 2)][1].copy()",
    "elem temp wr": "val y = [Wr(n + 1, n + 2)][0].a",
    "elem temp copy2": "val xs = [Cp(n + 1)]\nval y = xs.copy()[0]",
    "key put f": "val c = Ky(n + 1)\nvar m: Map[Ky, Int] = Map()\nm.put(c, f(2))",
    "key put val": "val c = Ky(n + 1)\nval d = Cp(n + 2)\nvar m: Map[Ky, Cp] = Map()\nm.put(c, d)",
    "set copy": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nval z = m.copy()",
    "field idx assign": "val c = Cp(n + 1)\nvar xs = [Wr(n + 3, n + 4)]\nxs[f(2)].a = c",
    "two args": "val c = Cp(n + 1)\nval y = par2(give(c), f(2))",
    "map 5": "var m: Map[Int, Cp] = Map()\nfor q in range(5) { m.put(q, Cp(n + 1)) }\nval z = m.copy()",
    "iface get copy": "val xs: [Sh] = [Q(n + 1), A(n + 2)]\nval y = xs[1].copy()",
    "opt list": "val xs: [Cp?] = [Cp(n + 1), null, Cp(n + 2)]\nval y = xs.copy()",
    "opt elem": "val xs: [Cp?] = [Cp(n + 1), null, Cp(n + 2)]\nval y = xs[2]",
    "rec enum match": "val t = T.Leaf(Cp(n + 1))\nmatch t {\n    T.Leaf(x) -> { see(0) }\n    T.Node(a, b) -> { }\n}",
    "rec enum node": "val t = T.Node(T.Leaf(Cp(n + 1)), T.Leaf(Cp(n + 2)))\nmatch t {\n    T.Node(a, b) -> { see(0) }\n    else -> { }\n}",
    "destruct ignored": "val t = (Cp(n + 1), 2)\nval (_, q) = t",
    "destruct ign temp": "val c = Cp(n + 1)\nval (_, q) = (c, 2)",
    "fnew copy": "val d = Pl(Cp(n + 1), 0).c.copy()",
    "fnew name": "val d = Pl(Cp(n + 1), 0).c",
    "fnew list": "val d = [Pl(Cp(n + 1), 0).c]",
    "fcall copy": "val d = mpl(Cp(n + 1)).c.copy()",
    "fcall name": "val d = mpl(Cp(n + 1)).c",
    "fcall lst copy": "val h = mhl([Cp(n + 1)])\nval d = mhl(h.xs).xs.copy()",
    "frc copy": "val d = mrc(Cp(n + 1)).c.copy()",
    "frc name": "val d = mrc(Cp(n + 1)).c",
    "fshared copy": "val d = (shared Pl(Cp(n + 1), 0)).c.copy()",
    "felem temp copy": "val d = [Pl(Cp(n + 1), 0)][0].c.copy()",
    "felem temp": "val d = [Pl(Cp(n + 1), 0)][0].c",
    "fmapget copy": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval d = (m.get(1), 1)",
    "fdeep copy": "val d = Dp(Pl(Cp(n + 1), 0)).p.c.copy()",
    "fdeep name": "val d = Dp(Pl(Cp(n + 1), 0)).p.c",
    "fwr copy": "val d = Wr(n + 1, n + 2).b.copy()",
    "fret": "val d = rfn(1)",
    "rec enum keep": "val t = T.Leaf(Cp(n + 1))\nmatch t {\n    T.Leaf(x) -> {\n        see(0)\n        val y = x\n    }\n    T.Node(a, b) -> { }\n}",
    "rec enum name": "val t = T.Leaf(Cp(n + 1))\nval u = t",
    "rec enum copy": "val t = T.Node(T.Leaf(Cp(n + 1)), T.Leaf(Cp(n + 2)))\nval u = t.copy()",
    "match list": "val r: R = R.L([Cp(n + 1)])\nmatch r {\n    R.L(xs) -> { see(0) }\n    R.O(o) -> { }\n    R.S(s) -> { }\n}",
    "match opt": "val r: R = R.O(Cp(n + 1))\nmatch r {\n    R.O(o) -> { see(0) }\n    R.L(xs) -> { }\n    R.S(s) -> { }\n}",
    "match opt list": "val r = R2.P([Cp(n + 1)])\nmatch r {\n    R2.P(o) -> { see(0) }\n    R2.Q -> { }\n}",
    "match iface in enum": "val r = R.S(Q(n + 1))\nmatch r {\n    R.S(s) -> { see(0) }\n    else -> { }\n}",
    "map iface get": "var m: Map[Int, Sh] = Map()\nm.put(1, Q(n + 1))\nval z = m.get(1).side()",
    "map iface for": "var m: Map[Int, Sh] = Map()\nm.put(1, Q(n + 1))\nfor (k, v) in m { see(0) }",
    "map iface copy": "var m: Map[Int, Sh] = Map()\nm.put(1, Q(n + 1))\nval z = m.copy()",
    "map list get": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nval z = m.get(1).len()",
    "map list for": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nfor (k, v) in m { see(0) }",
    "map list values": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nval z = m.values()",
    "spawn list": "val xs = [Cp(n + 1)]\nval h = spawn(\"t\") { return xs.len() }\nval z = await h",
    "spawn list elem": "val xs = [Cp(n + 1)]\nval h = spawn(\"t\") { return xs[0].k }\nval z = await h",
    "spawn fixed": "val a: [Cp; 2] = [Cp(n + 1), Cp(n + 2)]\nval h = spawn(\"t\") { return a[0].k }\nval z = await h",
    "spawn tuple": "val a = (Cp(n + 1), 2)\nval h = spawn(\"t\") {\n    val (p, q) = a\n    return q\n}\nval z = await h",
    "spawn enum": "val a = E.B(Cp(n + 1))\nval h = spawn(\"t\") {\n    match a {\n        E.C -> { return 1 }\n        else -> { return 2 }\n    }\n}\nval z = await h",
    "spawn map": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval w = m.copy()\nval h = spawn(\"t\") { return w.len() }\nval z = await h",
    "stage list": "val xs = [Cp(n + 1)]\nval q = [0]\nval z = q.map(func(j: Int) -> Int { return xs[j].k })",
    "stage obj": "val c = Cp(n + 1)\nval q = [0]\nval z = q.map(func(j: Int) -> Int { return c.k })",
    "lent lambda list": "val xs = [Cp(n + 1)]\nval z = app(func() -> Int { return xs.len() })",
    "lent lambda obj": "val c = Cp(n + 1)\nval z = app(func() -> Int { return c.k })",
    "gen box": "val b = Bx(Cp(n + 1))\nval c = b",
    "match lent sub": "val xs = [E.B(Cp(n + 1))]\nmatch xs[0] {\n    E.B(x) -> { see(0) }\n    else -> { }\n}",
    "while get": "var i = 0\nval xs = [Cp(n + 1), Cp(n + 2)]\nwhile i < 2 {\n    val y = xs[i]\n    i += 1\n}",
    "spawn var": "var c = Cp(n + 1)\nval h = spawn(\"t\") { return c.k }\nval z = await h\nsee(0)",
    "spawn wr": "val c = Wr(n + 1, n + 2)\nval h = spawn(\"t\") { return 3 }\nval z = await h\nsee(0)",
    "capture two": "val c = Cp(n + 1)\nval d = Cp(n + 2)\nval g = func() -> Int { return d.k + c.k }\nsee(0)",
    "stage named fn": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.map(give)",
    "filter named": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.filter(yes)",
}

STATE = '''import atomic
val GATE = Mutex(0)
val NEXT = Mutex(0)
val AT = AtomicInt.new(0)
val TOK = Channel[Int](1)
val DONE = Channel[Int](16)
var hits = 0
var flag = false
object Cp {
    var k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
}
object Cond {
    var k: Int
    init(k: Int) { self.k = k }
    copy { if self.k == 0 { hits += 1 } }
}
object Safe {
    var k: Int
    init(k: Int) { self.k = k }
    copy {
        val g = GATE.lock()
        hits += 1
    }
}
object Grow {
    var k: Int
    init(k: Int) { self.k = k }
    copy {
        self.k += 1
        if self.k == 1 { hits += 1 }
    }
}
object Two {
    val a: Grow
    val b: Int
    init(k: Int) {
        self.a = Grow(k)
        self.b = k
    }
    copy { if self.a.k == 1 { hits += 1 } }
}
object Third {
    var n: Int
    val k: Int
    init(k: Int) {
        self.n = 0
        self.k = k
    }
    copy {
        self.n += 1
        if self.n == 3 and self.k == 0 { hits += 1 }
    }
}
object Tally {
    var n: Int
    init() { self.n = 0 }
    copy { self.n += 1 }
}
object Over {
    val a: Tally
    val k: Int
    init(k: Int) {
        self.a = Tally()
        self.k = k
    }
    copy { if self.a.n == 1 and self.k == 0 { hits += 1 } }
}
object Kc impl Hashable {
    val k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
    pure func hash() -> Int { return self.k % 2 }
    pure func equals(o: Hashable) -> Bool {
        match o {
            Kc(x) -> { return x.k == self.k }
            else -> { return false }
        }
    }
}
object Ks impl Hashable {
    var k: Int
    val by: Int
    init(k: Int, by: Int) {
        self.k = k
        self.by = by
    }
    copy {
        hits += 1
        self.k = self.k / self.by
    }
    pure func hash() -> Int { return self.k % 2 }
    pure func equals(o: Hashable) -> Bool {
        match o {
            Ks(x) -> { return x.k == self.k }
            else -> { return false }
        }
    }
}
object Near impl Hashable {
    val k: Int
    init(k: Int) { self.k = k }
    pure func hash() -> Int { return 0 }
    pure func equals(o: Hashable) -> Bool {
        match o {
            Near(x) -> { return x.k - self.k < 2 and self.k - x.k < 2 }
            else -> { return false }
        }
    }
}
func merged(by: Int) -> Int {
    val g = GATE.lock()
    var s: Set[Ks] = Set()
    s.add(Ks(0, by))
    s.add(Ks(1, by))
    val z = s.copy()
    return z.len()
}
func merged_map(by: Int) -> Int {
    val g = GATE.lock()
    var m: Map[Ks, Int] = Map()
    m.put(Ks(0, by), 1)
    m.put(Ks(1, by), 2)
    val z = m.copy()
    return z.len()
}
func second_of(by: Int) -> Int {
    val g = GATE.lock()
    var m: Map[Ks, Int] = Map()
    m.put(Ks(0, by), 1)
    m.put(Ks(1, by), 2)
    var last = 0
    for (k, v) in m { if v > last { last = v } }
    return last
}
func near_one() -> Int {
    var m: Map[Near, Int] = Map()
    m.put(Near(1), 1)
    m.put(Near(3), 3)
    m.remove(Near(1))
    m.put(Near(5), 5)
    return m.get(Near(4))
}
object Kn impl Hashable {
    val k: Int
    init(k: Int) { self.k = k }
    pure func hash() -> Int { return self.k % 2 }
    pure func equals(o: Hashable) -> Bool {
        match o {
            Kn(x) -> { return x.k == self.k }
            else -> { return false }
        }
    }
}
func asked(k: Int) -> Result[Cond, String] {
    if k == 0 { return Result.Err("none") }
    return Result.Ok(Cond(k - 1))
}
func tried(k: Int) -> Result[Int, String] {
    val r = asked(k)
    val c = try r
    return Result.Ok(c.k)
}
interface Sh { readonly func id() -> Int }
object Q impl Sh {
    val k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
    readonly func id() -> Int { return self.k }
}
object Pq impl Sh {
    val k: Int
    init(k: Int) { self.k = k }
    readonly func id() -> Int { return self.k }
}
enum En { A(Cp), B(Int), C }
object Bunch { var c: Cp?
    var xs: [Cp]
    init() { self.c = null
        self.xs = [] } }
func claim() -> Cp? {
    val g = NEXT.lock()
    val n = g.get()
    g.set(n + 1)
    if n == 0 { return Cp(1) }
    return null
}
func claims() -> [Cp] {
    val g = NEXT.lock()
    val n = g.get()
    g.set(n + 1)
    if n == 0 { return [Cp(1)] }
    return []
}
func some(i: Int) -> Cp? {
    if i == 0 { return Cp(1) }
    return null
}
func shp(i: Int) -> Sh {
    if i == 0 { return Q(1) }
    return Pq(1)
}
func en(i: Int) -> En {
    if i == 0 { return En.A(Cp(1)) }
    return En.B(1)
}
func pick(x: Cp, b: Bool) -> Cp {
    if b { return x }
    return Cp(3)
}
func wait() -> Int { return TOK.recv() }
func if_(i: Int) -> Int {
    if i == 0 { return 2 }
    return 0
}
func with_(f: func() -> Void) {
    val g = GATE.lock()
    f()
}
func show(xs: [Cp]) { }
func bump() { hits += 1 }
'''

OWN = {
    "claim": "val o = claim()\nval p = o",
    "claim list": "val o = claims()\nval p = o.copy()",
    "claim if": "val o = claim()\nif o != null { val p = o }",
    "some": "GATE.lock().set(1)\nval o = some(i)\nval p = o",
    "shape": "GATE.lock().set(1)\nval s = shp(i)\nval p = s.copy()",
    "enum": "GATE.lock().set(1)\nval s = en(i)\nval p = s",
    "enum match": "GATE.lock().set(1)\nval s = en(i)\nmatch s {\n    En.A(x) -> { }\n    else -> { }\n}",
    "empty": "GATE.lock().set(1)\nval xs: [Cp] = []\nval p = xs.copy()",
    "some pushed": "GATE.lock().set(1)\nvar xs: [Cp] = []\nif i == 0 { xs.push(Cp(1)) }\nval p = xs.copy()",
    "filled": "GATE.lock().set(1)\nvar xs: [Cp] = []\nxs.push(Cp(0))\nxs.clear()\nval p = xs.copy()",
    "slice none": "GATE.lock().set(1)\nval xs = [Cp(1), Cp(2)]\nval p = xs[i / 7..i / 7]\nif i == 0 { val q = xs[0..1] }",
    "filter one": "GATE.lock().set(1)\nval xs = [Cp(i)]\nval p = xs.filter(func(x: Cp) -> Bool { return x.k == 0 })",
    "cond": "GATE.lock().set(1)\nval xs = [Cond(i)]\nval p = xs.copy()",
    "cond2": "GATE.lock().set(1)\nval xs = [Cond(i + 5), Cond(i)]\nval p = xs.copy()",
    "safe": "GATE.lock().set(1)\nval xs = [Safe(i)]\nval p = xs.copy()",
    "grow": "GATE.lock().set(1)\nval xs = [Grow(i)]\nval p = xs.copy()",
    "two": "GATE.lock().set(1)\nval xs = [Two(i)]\nval p = xs.copy()",
    "two one": "GATE.lock().set(1)\nval xs = [Two(i * 4)]\nval q = [Two(9)]\nval p = q.copy()",
    "ticket": "val xs = [Cp(1)]\nif AT.add(1) == 1 { val p = xs.copy() }",
    "token": "val xs = [Cp(1)]\nval t = TOK.recv()\nval p = xs.copy()\nTOK.send(t)",
    "token elem": "val xs = [Cp(1)]\nval t = TOK.recv()\nfor x in xs { val p = x }\nTOK.send(t)",
    "token arg": "val c: Cp? = Cp(1)\nval p = (wait(), c)\nTOK.send(1)",
    "token ins": "val c = [Cp(1)]\nvar q: [Cp] = []\nq.insert(wait() - 1, c[0])\nTOK.send(1)",
    "token put": "val c = [Cp(1)]\nvar q: Map[Int, Cp] = Map()\nq.put(wait(), c[0])\nTOK.send(1)",
    "take": "GATE.lock().set(1)\nvar xs = [Cp(1)]\nval p = xs.take()",
    "ret_if": "GATE.lock().set(1)\nval c = Cp(1)\nval p = pick(c, i == 0)",
    "get_or": "GATE.lock().set(1)\nvar m: Map[Int, Cp] = Map()\nif i == 0 { m.put(1, Cp(1)) }\nval p = m.get_or(1, Cp(2))",
    "find": "GATE.lock().set(1)\nvar m: Map[Int, Cp] = Map()\nif i == 0 { m.put(1, Cp(1)) }\nval p = m.find(1)",
    "map vals": "GATE.lock().set(1)\nvar m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nfor k in m.keys() { val z = k }",
    "box": "GATE.lock().set(1)\nvar b = Bunch()\nif i == 0 { b.c = Cp(1) }\nval p = b.c",
    "held list": "val g = GATE.lock()\nval xs = [Cp(1)]\nval p = xs.copy()",
    "held for": "val g = GATE.lock()\nval xs = [Cp(1)]\nfor x in xs { val y = x }",
    "held fn": "with_(func() {\n    val xs = [Cp(1)]\n    val p = xs.copy()\n})",
    "flag": "val xs = [Cp(1)]\nvar mine = false\nif i == 3 {\n    val g = GATE.lock()\n    if g.get() == 0 {\n        g.set(1)\n        mine = true\n    }\n}\nif mine { val p = xs.copy() }",
    "once lock": "val xs = [Cp(1)]\nvar mine = false\nif i >= 0 {\n    val g = GATE.lock()\n    if g.get() == 0 {\n        g.set(1)\n        mine = true\n    }\n}\nif mine { val p = xs.copy() }",
    "defer unlock": "val g = GATE.lock()\nval xs = [Cp(1)]\ndefer show(xs.copy())",
    "after copy": "val c = Safe(1)\nval d = c\nGATE.lock().set(i)",
    "after copy own": "GATE.lock().set(1)\nval c = [Cond(i + 1)]\nval d = c.copy()\nif i == 3 { bump() }",
    "second copy": "GATE.lock().set(1)\nval c = [Third(i)]\nval d = c.copy()\nval e = d.copy()\nval f = e.copy()",
    "second copy once": "GATE.lock().set(1)\nval c = [Third(0)]\nval d = c.copy()\nval e = d.copy()\nval f = d.copy()",
    "outer": "GATE.lock().set(1)\nval w = [Over(i)]\nval p = w.copy()",
    "outer late": "GATE.lock().set(1)\nval w = [Over(0)]\nif i == 0 { val p = w.copy() }",
    "key equal": "GATE.lock().set(1)\nvar m: Set[Kn] = Set()\nm.add(Kn(i + 1))\nm.add(Kn(1 + i))\nif m.len() == 2 { bump() }",
    "key held": "val g = GATE.lock()\nvar m: Map[Kc, Int] = Map()\nm.put(Kc(1), 1)\nval p = m.copy()",
    "keys merged": "if merged(2) == 2 { bump() }",
    "keys merged map": "if merged_map(2) == 2 { bump() }",
    "key of each": "if second_of(2) == 2 { bump() }",
    "key near two": "GATE.lock().set(1)\nif near_one() == 3 { bump() }",
    "count values": "GATE.lock().set(1)\nvar m: Map[Int, Tally] = Map()\nm.put(1, Tally())\nif m.values()[0].n == 0 { bump() }",
    "count each": "GATE.lock().set(1)\nvar m: Map[Int, Tally] = Map()\nm.put(1, Tally())\nfor (k, v) in m { if v.n == 0 { bump() } }",
    "count copy": "GATE.lock().set(1)\nvar m: Map[Int, Tally] = Map()\nm.put(1, Tally())\nval p = m.copy()\nif p.get(1).n == 1 { bump() }",
}

RACES = {
    "claim other": "val o = claim()\nval c: Cp? = Cp(2)\nval p = c",
    "some": "GATE.lock().set(1)\nval o = some(i / 2)\nval p = o",
    "shape": "GATE.lock().set(1)\nval s = shp(i / 2)\nval p = s.copy()",
    "enum": "GATE.lock().set(1)\nval s = en(i / 2)\nval p = s",
    "enum match": "GATE.lock().set(1)\nval s = en(i / 2)\nmatch s {\n    En.A(x) -> { }\n    else -> { }\n}",
    "some pushed": "GATE.lock().set(1)\nvar xs: [Cp] = []\nif i < 2 { xs.push(Cp(1)) }\nval p = xs.copy()",
    "filter two": "GATE.lock().set(1)\nval xs = [Cp(i / 2)]\nval p = xs.filter(func(x: Cp) -> Bool { return x.k == 0 })",
    "cond": "GATE.lock().set(1)\nval xs = [Cond(i / 2)]\nval p = xs.copy()",
    "cond2": "GATE.lock().set(1)\nval xs = [Cond(i + 5), Cond(i / 2)]\nval p = xs.copy()",
    "grow": "GATE.lock().set(1)\nval xs = [Grow(i / 2)]\nval p = xs.copy()",
    "token late": "val xs = [Cp(1)]\nval t = TOK.recv()\nTOK.send(t)\nval p = xs.copy()",
    "token arg": "val c: Cp? = Cp(1)\nval p = (c, wait())\nTOK.send(1)",
    "token put": "val c = [Cp(1)]\nvar q: [Cp] = []\nq.push(c[0])\nval t = wait()\nTOK.send(1)",
    "ret_if": "GATE.lock().set(1)\nval c = Cp(1)\nval p = pick(c, i < 2)",
    "get_or": "GATE.lock().set(1)\nvar m: Map[Int, Cp] = Map()\nif i < 2 { m.put(1, Cp(1)) }\nval p = m.get_or(1, Cp(2))",
    "find": "GATE.lock().set(1)\nvar m: Map[Int, Cp] = Map()\nif i < 2 { m.put(1, Cp(1)) }\nval p = m.find(1)",
    "box": "GATE.lock().set(1)\nvar b = Bunch()\nif i < 2 { b.c = Cp(1) }\nval p = b.c",
    "two locks": "if i % 2 == 0 {\n    val g = GATE.lock()\n    val xs = [Cp(1)]\n    val p = xs.copy()\n} else {\n    val g = NEXT.lock()\n    val xs = [Cp(1)]\n    val p = xs.copy()\n}",
    "claim same": "if i < 2 {\n    val o = [Cp(1)]\n    val q = NEXT.lock().get()\n    val p = o.copy()\n}",
    "deep": "GATE.lock().set(1)\nvar b = Bunch()\nb.xs.push(Cp(1))\nval p = b.xs.copy()",
    "defer": "GATE.lock().set(1)\nval xs = [Cp(1)]\ndefer show(xs.copy())",
    "after copy": "GATE.lock().set(1)\nval c = Safe(1)\nval d = c\nbump()",
    "after copy two": "GATE.lock().set(1)\nval c = Cond(i)\nval d = c\nval e = Cond(i - 1)\nval f = e",
    "second copy": "GATE.lock().set(1)\nval c = Third(i / 2)\nval d = c\nval e = d\nval f = e",
    "outer": "GATE.lock().set(1)\nval w = Over(i / 2)\nval p = w",
    "key two": "GATE.lock().set(1)\nvar m: Set[Kn] = Set()\nm.add(Kn(i + 1))\nm.add(Kn(2 + i))\nif m.len() == 2 { bump() }",
    "key left": "GATE.lock().set(1)\nvar m: Map[Kc, Int] = Map()\nm.put(Kc(1), 1)\nm.remove(Kc(2))\nval p = m.copy()",
    "try ok": "GATE.lock().set(1)\nval r = tried(i / 2 + 1)\nmatch r {\n    Result.Ok(k) -> { bump() }\n    Result.Err(e) -> { }\n}",
    "try copy": "GATE.lock().set(1)\nval r = tried(1)",
    "closure": "GATE.lock().set(1)\nvar c = Cond(1)\nval f = func() { c = Cond(i / 2) }\nf()\nval d = c",
    "keys apart": "if merged(1) == 2 { bump() }",
    "keys apart map": "if merged_map(1) == 2 { bump() }",
    "key of each": "if second_of(1) == 2 { bump() }",
    "count each": "GATE.lock().set(1)\nvar m: Map[Int, Tally] = Map()\nm.put(1, Tally())\nfor (k, v) in m { if v.n == 1 { bump() } }",
    "count copy": "GATE.lock().set(1)\nvar m: Map[Int, Tally] = Map()\nm.put(1, Tally())\nval p = m.copy()\nif p.get(1).n == 2 { bump() }",
}

# A table that `main` filled is the same one in every turn: what comes before
# the loop, and the turn.
MAIN_OWN = {
    "one copies": ("var m: Map[Kc, Int] = Map()\nm.put(Kc(1), 5)", "if i == 3 { val z = m.copy() }"),
    "empty": ("var m: Set[Kc] = Set()\nm.add(Kc(1))\nm.remove(Kc(1))", "val z = m.copy()"),
    "cleared": ("var m: Set[Kc] = Set()\nm.add(Kc(1))\nm.clear()", "val z = m.values()"),
    "held": ("var m: Set[Kc] = Set()\nm.add(Kc(1))", "val g = GATE.lock()\nval z = m.copy()"),
    "own key": ("var m: Map[Kn, Int] = Map()\nm.put(Kn(1), 1)\nm.put(Kn(2), 2)", "if m.get(Kn(1)) == i { bump() }"),
    "not in": ("var m: Set[Kn] = Set()\nfor q in range(4) { m.add(Kn(q)) }", "if m.has(Kn(9)) { bump() }"),
    "global not in": ("GS.add(Kc(1))\nGS.add(Kc(2))", "if GS.has(Kc(3)) { bump() }"),
    "after a new key": ("var m: Set[Kn] = Set()\nm.add(Kn(1))\nm.remove(Kn(1))\nm.add(Kn(2))", "var z = m.copy()\nz.add(Kn(5))\nif z.len() != 2 { bump() }"),
}
MAIN_RACES = {
    "map": ("var m: Map[Kc, Int] = Map()\nm.put(Kc(1), 5)", "val z = m.copy()"),
    "set": ("var m: Set[Kc] = Set()\nm.add(Kc(1))", "val z = m.copy()"),
    "two": ("var m: Set[Kc] = Set()\nm.add(Kc(1))\nm.add(Kc(2))", "val z = m.copy()"),
    "filled in a loop": ("var m: Map[Kc, Int] = Map()\nfor q in range(6) { m.put(Kc(q), q) }", "val z = m.copy()"),
    "long loop": ("var m: Set[Kc] = Set()\nfor q in range(150) {\n    val t = [Kn(q), Kn(1)]\n    m.add(Kc(t[0].k % 2))\n}", "val z = m.copy()"),
    "values": ("var m: Set[Kc] = Set()\nm.add(Kc(1))\nm.add(Kc(2))", "val z = m.values()"),
    "keys": ("var m: Map[Kc, Int] = Map()\nm.put(Kc(1), 5)", "val z = m.keys()"),
    "each": ("var m: Set[Kc] = Set()\nm.add(Kc(1))", "for k in m { val g = GATE.lock() }"),
    "is in": ("var m: Set[Kn] = Set()\nfor q in range(4) { m.add(Kn(q)) }", "if m.has(Kn(2)) { bump() }"),
    "global": ("GS.add(Kc(1))\nGS.add(Kc(2))", "val z = GS.copy()"),
    "global is in": ("GS.add(Kc(1))\nGS.add(Kc(2))", "if GS.has(Kc(2)) { bump() }"),
    "after a new key": ("var m: Set[Kn] = Set()\nm.add(Kn(1))\nm.remove(Kn(1))\nm.add(Kn(2))", "var z = m.copy()\nz.add(Kn(5))\nif z.len() == 2 { bump() }"),
}

SAME = ("fret", "lret field", "lret elem", "gret", "gret2", "gbl name", "gbl elem", "gbl copy", "gbl for", "elem temp call")
LEFT = ()

# Correct, and refused since the blocks a turn runs are held to writing a
# place of its own: a value that is always empty is the same in every turn,
# and a field moved out of a temporary counts as copied.
REFUSED = {}

COUNTED = "var made = 0\nfunc ev(n: Int) { made += 1 }\n"
PAGED = """object Page {
    var n: Int
    init() { self.n = 0 }
}
var pages = [%s]
func hit(p: shared Page) { p.n += 1 }
func ev(n: Int) { hit(pages[n]) }
""" % ", ".join(["shared Page()"] * PAGES)


def indent(body, by):
    return "".join(" " * by + line + "\n" for line in body.split("\n"))


def call(args):
    p = subprocess.run(args, capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


def copies(ironc, tmp):
    """How often each shape runs a `copy` block."""
    text = COUNTED + HEAD
    for i, body in enumerate(SHAPES.values()):
        text += "func shape%d(n: Int) {\n%s}\n" % (i, indent(body, 4))
    text += "func main() {\n"
    for i in range(len(SHAPES)):
        text += "    made = 0\n    shape%d(0)\n    println(\"{made}\")\n" % i
    path = os.path.join(tmp, "all.iron")
    with open(path, "w") as f:
        f.write(text + "}\n")
    code, out = call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if code:
        sys.exit("the shapes do not build:\n" + out[:4000])
    code, out = call([path + ".out"])
    if code or len(out.split()) != len(SHAPES):
        sys.exit("the shapes do not run:\n" + out[-2000:])
    return dict(zip(SHAPES, map(int, out.split())))


def refused(ironc, path, text):
    """None: another error than E0380."""
    with open(path, "w") as f:
        f.write(text)
    code, out = call([ironc, "check", "--borrow-check=off", path])
    if code == 0:
        return False, ""
    return (True if set(re.findall(r"error\[(E\d+)\]", out)) == {"E0380"} else None), out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    cells = []   # name, text, is it to be refused
    with tempfile.TemporaryDirectory() as tmp:
        made = copies(ironc, tmp)
        for name, body in SHAPES.items():
            for twin, n in (("own", "i * 16"), ("race", "(i % 2) * 16")):
                text = PAGED + HEAD + "func main() {\n    for i in range(8) parallel {\n        val n = %s\n%s    }\n}\n" % (n, indent(body, 8))
                races = made[name] > 0 and (twin == "race" or name in SAME)
                if name in REFUSED and made[name]:
                    sys.exit("%s: in REFUSED and it copies: a race is no false refusal" % name)
                cells.append(("%s, %s" % (name, twin), text, (races and name not in LEFT) or name in REFUSED, races))
        for table, races in ((OWN, False), (RACES, True)):
            for name, body in table.items():
                text = STATE + "func main() {\n    TOK.send(1)\n    for i in range(8) parallel {\n%s    }\n    println(\"{hits}\")\n}\n" % indent(body, 8)
                cells.append((("race: " if races else "own: ") + name, text, races, races))
        for table, races in ((MAIN_OWN, False), (MAIN_RACES, True)):
            for name, (before, body) in table.items():
                text = STATE + "var GS: Set[Kc] = Set()\nfunc main() {\n%s    hits = 0\n    for i in range(8) parallel {\n        GATE.lock().set(1)\n%s    }\n    println(\"{hits}\")\n}\n" % (indent(before, 4), indent(body, 8))
                cells.append(("main, " + ("race: " if races else "own: ") + name, text, races, races))
        bad = []

        def one(at):
            name, text, want, races = cells[at]
            is_refused, out = refused(ironc, os.path.join(tmp, "c%d.iron" % at), text)
            if is_refused is None:
                return "%s: another error: %s" % (name, out[:600])
            if is_refused == want:
                return None
            if is_refused:
                return "%s: in LEFT and refused: take it off" % name if races else "%s: a correct program is refused: %s" % (name, out[:600])
            if not races:
                return "%s: in REFUSED (%s) and accepted: take it off" % (name, REFUSED[name.rsplit(", ", 1)[0]])
            return "%s: a race is accepted" % name

        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(one, range(len(cells))) if b]
    for b in bad:
        print(b)
    copying = sum(1 for n in made.values() if n)
    print("turn_copy_value_matrix %s: %d shapes that copy and %d that do not, %d loops, %d of them known false refusals, %d wrong"
          % ("FAILED" if bad else "OK", copying, len(made) - copying, len(cells), 2 * len(REFUSED), len(bad)))
    # A table that lost its shapes must not pass.
    return 1 if bad or copying < 100 or len(made) - copying < 30 else 0


if __name__ == "__main__":
    sys.exit(main())
