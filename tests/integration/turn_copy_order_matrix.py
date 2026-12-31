#!/usr/bin/env python3
"""How often the `copy` blocks of a turn run, and on what (#4049).

A build without the checker follows the turns of a parallel `for` past the
copies they make, so it must know how often each value is copied. Here every
block counts the copies that its value has behind it (`g`) and writes the page
that `k` and `g` say. The shapes of this file and of turn_copy_value_matrix.py
run once, which tells the pages of each. Then one turn runs the shape beside
another one that writes

    each of these pages, on its own    refused with E0380
    all the pages that it does not     accepted

so a copy too many, one too few and one of another value are all seen. The
pages of a shape in LEFT that are not refused are not followed.

Usage: turn_copy_order_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import sys
import tempfile

import turn_copy_value_matrix as value

PAGES = 104   # `k` is at the most 5, and from 201 on for what a global has

MORE_HEAD = '''func mkl2(n: Int) -> [Cp] { return [Cp(n + 1)] }
func mhl2(n: Int) -> Hl { return Hl([Cp(n + 1)]) }
func mrc2(n: Int) -> shared Pl { return shared Pl(Cp(n + 1), 0) }
func rs(n: Int) -> Result[Cp, String] { return Result.Ok(Cp(n + 1)) }
func rs2(n: Int) -> Result[Pl, String] { return Result.Ok(Pl(Cp(n + 1), 0)) }
func trq(n: Int) -> Result[Int, String] {
    val y = try rs(n)
    return Result.Ok(y.k)
}
func trw(n: Int) -> Result[Int, String] {
    val y = (try rs2(n)).c
    return Result.Ok(y.k)
}
func trz(n: Int) -> Result[Int, String] {
    val r = rs(n)
    val y = try r
    return Result.Ok(y.k)
}
object Bo {
    val o: Cp?
}
object Be {
    val e: E
}
object Bt {
    val t: (Cp, Int)
}
object Bs {
    val s: Sh
}
object Wl {
    val xs: [Wr]
}
object Cl {
    val xs: [Cp]
}
object Gi {
    var m: Int
    init() { self.m = 0 }
    copy { self.m += 1 }
}
object Ou {
    val a: Gi
    val k: Int
    init(k: Int) {
        self.a = Gi()
        self.k = k
    }
    copy { if self.a.m == 1 { ev(self.k) } }
}
object Se {
    var m: Int
    val k: Int
    init(k: Int) {
        self.m = 0
        self.k = k
    }
    copy {
        self.m += 1
        if self.m == 2 { ev(self.k) }
    }
}
func gse(x: Se) -> Se { return x }
func gwa(w: Wr) -> Cp { return w.a }
func chg(var c: Cp, k: Int) { c.k = k }
func slen(m: Set[Ky]) -> Int { return m.len() }
func opd(o: Cp?) -> Int {
    if o == null { return 0 }
    return o.k
}
func mwl(n: Int) -> Wl { return Wl([Wr(n + 1, n + 2)]) }
func mrw(n: Int) -> shared Wr { return shared Wr(n + 1, n + 2) }
func mrd(n: Int) -> shared Dp { return shared Dp(Pl(Cp(n + 1), 0)) }
func mrl(n: Int) -> shared Cl { return shared Cl([Cp(n + 1)]) }
func mtu(n: Int) -> (Cp, Int) { return (Cp(n + 1), 2) }
func mop(n: Int) -> Cp? { return Cp(n + 1) }
func msh(n: Int) -> Sh { return Q(n + 1) }
func rl(n: Int) -> Result[[Cp], String] { return Result.Ok([Cp(n + 1)]) }
func rx(n: Int) -> Result[Cp, String] { return Result.Err("no") }
func rh(n: Int) -> Result[shared Pl, String] { return Result.Ok(shared Pl(Cp(n + 1), 0)) }
func q4(n: Int) -> Result[Int, String] { return Result.Ok(par(try rs(n))) }
func q5(n: Int) -> Result[Int, String] {
    val r = rs(n)
    val a = try r
    val b = try r
    return Result.Ok(0)
}
func q6(n: Int) -> Result[Int, String] {
    val r = rs2(n)
    val a = (try r).c
    return Result.Ok(0)
}
func q7(n: Int) -> Result[Int, String] {
    val a = (try rl(n))[0]
    return Result.Ok(0)
}
func trp(r: Result[Cp, String]) -> Result[Int, String] {
    val a = try r
    return Result.Ok(0)
}
func q8(n: Int) -> Result[Int, String] {
    val a = try rx(n)
    val b = Cp(n + 1)
    val c = b
    return Result.Ok(0)
}
func q9(n: Int) -> Result[Int, String] {
    val a = try rs(n)
    val b = a
    return Result.Ok(0)
}
func q10(n: Int) -> Result[Int, String] {
    val a = (try rh(n)).c
    return Result.Ok(0)
}
func q11(n: Int) -> Result[Cp, String] { return Result.Ok(try rs(n)) }
func q12(n: Int) -> Result[Int, String] {
    val a = (try rs(n), 1)
    return Result.Ok(0)
}
func q13(n: Int) -> Result[Int, String] {
    val r = rs(n)
    val a = [try r]
    return Result.Ok(0)
}
func q14(n: Int) -> Result[Int, String] {
    val a = (try rs(n)).copy()
    return Result.Ok(0)
}
func tr4(n: Int) -> Int {
    val r = q4(n)
    return 0
}
func tr5(n: Int) -> Int {
    val r = q5(n)
    return 0
}
func tr6(n: Int) -> Int {
    val r = q6(n)
    return 0
}
func tr7(n: Int) -> Int {
    val r = q7(n)
    return 0
}
func tr8(n: Int) -> Int {
    val r = q8(n)
    return 0
}
func tr9(n: Int) -> Int {
    val r = q9(n)
    return 0
}
func tr10(n: Int) -> Int {
    val r = q10(n)
    return 0
}
func tr11(n: Int) -> Int {
    val r = q11(n)
    return 0
}
func tr12(n: Int) -> Int {
    val r = q12(n)
    return 0
}
func tr13(n: Int) -> Int {
    val r = q13(n)
    return 0
}
func tr14(n: Int) -> Int {
    val r = q14(n)
    return 0
}
func tr(n: Int) -> Int {
    val r = trq(n)
    return 0
}
func tr2(n: Int) -> Int {
    val r = trw(n)
    return 0
}
func tr3(n: Int) -> Int {
    val r = trz(n)
    return 0
}
'''

# (`n` is 0)
MORE = {
    "get temp call": "val y = mkl2(n).get(0)",
    "get temp copy": "val xs = [Cp(n + 1)]\nval y = xs.copy().get(0)",
    "get temp if": "val g = mkl2(n).get(0)\nif g != null { see(0) }",
    "get temp null": "val g = mkl2(n).get(0) == null",
    "get temp arg": "val g = op(mkl2(n).get(0))",
    "try name": "val y = tr(n)",
    "try field": "val y = tr2(n)",
    "try stmt": "val y = tr3(n)",
    "tmp list field": "val y = Hl([Cp(n + 1)]).xs[0]",
    "tmp list field call": "val y = mhl2(n).xs[0]",
    "tmp list field arg": "val y = par(mhl2(n).xs[0])",
    "tmp list field get": "val y = mhl2(n).xs.get(0)",
    "tmp list field copy": "val y = mhl2(n).xs[0].copy()",
    "tmp list field k": "val y = mhl2(n).xs[0].k",
    "closure var": "var c = Cp(200)\nval g = func() { c = Cp(n + 1) }\ng()\nval d = c",
    "closure var field": "var c = Cp(200)\nval g = func() { c.k = n + 1 }\ng()\nval d = c",
    "after first": "val c = Cp(200 + i)\nval d = c\nval e = Cp(n + 1)\nval h = e",
    "after first plain": "val c = Cp(200 + i)\nval d = c\nev(n + 1)",
    "frc call": "val d = mrc2(n).c",
    "frc arg": "val d = par(mrc2(n).c)",
    "frc list": "val xs = [mrc2(n)]\nval d = xs[0].c",
    "wr elem copy": "val y = [Wr(n + 1, n + 2)][0].a.copy()",
    "wr elem arg": "val y = par([Wr(n + 1, n + 2)][0].a)",
    "wr elem k": "val y = [Wr(n + 1, n + 2)][0].a.k",
    "wr field list a": "val y = mwl(n).xs[0].a",
    "wr field list b": "val y = mwl(n).xs[0].a.copy()",
    "wr field list arg": "val y = par(mwl(n).xs[0].a)",
    "wr name list a": "val w = mwl(n)\nval y = w.xs[0].a",
    "wr get": "val y = mwl(n).xs.get(0)",
    "wr rc": "val y = mrw(n).a",
    "wr rc copy": "val y = mrw(n).copy()",
    "wr rc deep": "val y = mrd(n).p.c",
    "wr rc deep copy": "val y = mrd(n).p.c.copy()",
    "wr rc deep p": "val y = mrd(n).p",
    "rc list": "val y = mrl(n).xs[0]",
    "rc list copy": "val y = mrl(n).xs[0].copy()",
    "rc list all": "val y = mrl(n).xs.copy()",
    "rc list arg": "val y = par(mrl(n).xs[0])",
    "rc list get": "val y = mrl(n).xs.get(0)",
    "elem rc": "val y = [mrc2(n)][0].c",
    "elem rc copy": "val y = [mrc2(n)][0].c.copy()",
    "elem rc arg": "val y = par([mrc2(n)][0].c)",
    "tuple temp destr": "val (a, b) = mtu(n)",
    "opt temp": "val y = mop(n)\nif y != null { val z = y }",
    "opt temp if": "val y = mop(n)\nif y != null { val z = y.k }",
    "opt field": "val y = Bo(mop(n)).o",
    "iface map keep": "var m: Map[Int, Sh] = Map()\nm.put(1, Q(n + 1))\nval z = m.get(1).copy()",
    "iface elem": "val xs: [Sh] = [Q(n + 1)]\nval z = xs[0].copy()",
    "iface temp copy": "val z = msh(n).copy()",
    "iface in obj": "val b = Bs(msh(n))\nval z = b.s.copy()",
    "iface temp in obj": "val z = Bs(msh(n)).s.copy()",
    "iface elem match": "val xs: [Sh] = [Q(n + 1)]\nmatch xs[0] {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface elem match two": "val xs: [Sh] = [Q(n + 1), A(n + 2)]\nfor x in range(2) {\n    match xs[x] {\n        A(y) -> { val z = y }\n        Q -> { }\n        else -> { }\n    }\n}",
    "iface elem match else": "val xs: [Sh] = [Q(n + 1)]\nmatch xs[0] {\n    A(x) -> { val z = x }\n    else -> { }\n}",
    "iface field match": "val b = Bs(msh(n))\nmatch b.s {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface field match temp": "match Bs(msh(n)).s {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface elem match temp": "match [msh(n)][0] {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface list get match": "val xs: [Sh] = [Q(n + 1)]\nmatch xs.get(0) {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface get match": "var m: Map[Int, Sh] = Map()\nm.put(1, Q(n + 1))\nmatch m.get(1) {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "wr field list whole": "val y = mwl(n).xs[0]",
    "wr field list k": "val y = mwl(n).xs[0].a.k",
    "wr field list in list": "val y = [mwl(n).xs[0].a]",
    "iface match val": "val s: Sh = Q(n + 1)\nmatch s {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "iface match temp": "match msh(n) {\n    Q(x) -> { val z = x }\n    else -> { }\n}",
    "arm payload arg": "val e = E.B(Cp(n + 1))\nmatch e {\n    E.B(x) -> { val z = par(x) }\n    else -> { }\n}",
    "arm two": "val e = E.A(Cp(n + 1), 2)\nmatch e {\n    E.A(x, y) -> { val z = [x, x] }\n    else -> { }\n}",
    "arm list": "val r: R = R.L([Cp(n + 1)])\nmatch r {\n    R.L(xs) -> { val z = xs.copy() }\n    else -> { }\n}",
    "arm list el": "val r: R = R.L([Cp(n + 1)])\nmatch r {\n    R.L(xs) -> { val z = xs[0] }\n    else -> { }\n}",
    "arm opt": "val r: R = R.O(Cp(n + 1))\nmatch r {\n    R.O(o) -> { val z = o }\n    else -> { }\n}",
    "map list el": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nval z = m.get(1)[0]",
    "map list keep": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nval z = m.get(1)\nval y = z.copy()",
    "map list for el": "var m: Map[Int, [Cp]] = Map()\nm.put(1, [Cp(n + 1)])\nfor (k, v) in m { val z = v[0] }",
    "map for keep": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nfor (k, v) in m { val z = v }",
    "map values keep": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval q = m.values()\nval z = q[0]",
    "map copy get": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval q = m.copy()\nval z = q.get(1)",
    "map copy twice": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nm.put(2, Cp(n + 1))\nval q = m.copy()\nval z = q.copy()",
    "get_or keep": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(n + 1))\nval c = Cp(n + 2)\nval g = m.get_or(2, c)\nval h = g",
    "try arg": "val y = tr4(n)",
    "try name twice": "val y = tr5(n)",
    "try name field": "val y = tr6(n)",
    "try list": "val y = tr7(n)",
    "try param": "val y = trp(rs(n))",
    "try err": "val y = tr8(n)",
    "try keep": "val y = tr9(n)",
    "try rc field": "val y = tr10(n)",
    "try ret": "val y = tr11(n)",
    "try in tuple": "val y = tr12(n)",
    "try name in list": "val y = tr13(n)",
    "try copy": "val y = tr14(n)",
    "closure two": "var c = Cp(n + 2)\nval g = func() { c = Cp(n + 1) }\ng()\ng()\nval d = c\nval e = d",
    "closure read": "var c = Cp(n + 2)\nval g = func() -> Int { return c.k }\nc = Cp(n + 1)\nval k = g()\nval d = c",
    "closure lent": "var c = Cp(n + 2)\nval k = app(func() -> Int {\n    c = Cp(n + 1)\n    return 0\n})\nval d = c",
    "closure inner copy": "var c = Cp(n + 1)\nval g = func() { val z = c }\ng()\ng()",
    "closure foreach": "var c = Cp(n + 2)\nval w = [1, 2]\nw.forEach(func(q: Int) { c = Cp(n + q) })\nval d = c",
    "outer block": "val w = Ou(n + 1)\nval v = w",
    "outer block two": "val w = Ou(n + 1)\nval v = w\nval u = v",
    "outer second": "val w = Se(n + 1)\nval v = w\nval u = v",
    "outer second list": "val w = [Se(n + 1), Se(n + 2)]\nval v = w.copy()\nval u = v.copy()\nval z = u[1]",
    "outer second once": "val w = Se(n + 1)\nval v = w\nval u = w",
    "outer second ret": "val w = Se(n + 1)\nval v = gse(w)\nval u = v",
    "outer second map": "var m: Map[Int, Se] = Map()\nm.put(1, Se(n + 1))\nval v = m.copy()\nval u = v.get(1)",
    "wr keep": "val w = Wr(n + 1, n + 2)\nvar v = w\nv.a = Cp(n + 3)\nval u = v",
    "wr set part": "val w = Wr(n + 1, n + 2)\nvar v = w\nv.a.k = n + 3\nval u = v\nval t = w",
    "var param": "var c = Cp(n + 1)\nchg(c, n + 2)\nval d = c",
    "swap": "var a = Cp(n + 1)\nvar b = Cp(n + 2)\nval t = a\na = b\nb = t",
    "list ops": "var xs = [Cp(n + 1), Cp(n + 2)]\nval a = xs[0]\nxs.push(a)\nxs.reverse()\nval z = xs.copy()",
    "loop grow": "var xs = [Cp(n + 1)]\nfor q in range(3) { xs.push(xs[q]) }",
    "while grow": "var c = Cp(n + 1)\nvar q = 0\nwhile q < 3 {\n    c = give(c)\n    q += 1\n}",
    "ret twice": "val c = Cp(n + 1)\nval d = give(give(c))",
    "ret arg elem": "val xs = [Cp(n + 1)]\nval d = give(xs[0])",
    "method ret": "val w = Wr(n + 1, n + 2)\nval d = gwa(w)",
    "slice copy": "val xs = [Cp(n + 1), Cp(n + 2), Cp(n + 3)]\nval ys = xs[1..3]\nval zs = ys[0..1]",
    "filter keep": "val xs = [Cp(n + 1), Cp(n + 2)]\nval ys = xs.filter(yes)\nval z = ys[1]",
    "take list": "var xs = [Cp(n + 1)]\nval ys = xs.take()\nval z = ys[0]",
    "pop keep": "var xs = [Cp(n + 1)]\nval c = xs[0]\nxs.push(c)\nval z = xs.pop()\nval y = z",
    "mutex twice": "val m = Mutex(Cp(n + 1))\nval z = m.lock().get()\nm.lock().set(z)\nval y = m.lock().get()",
    "spawn ret": "val c = Cp(n + 1)\nval h = spawn(\"t\") { return c }\nval z = await h\nval y = z",
    "capture call": "val c = Cp(n + 1)\nval g = func() -> Cp { return c }\nval d = g()\nval e = g()",
    "capture copy fn": "val c = Cp(n + 1)\nval g = func() -> Int { return c.k }\nval h = g\nval z = [g, h]",
    "opt else": "val o: Cp? = Cp(n + 1)\nval z = opd(o)",
    "k twice": "var m: Map[Ky, Int] = Map()\nval c = Ky(n + 1)\nm.put(c, 1)\nm.put(c, 2)\nval z = m.copy()",
    "k twice temp": "var m: Map[Ky, Int] = Map()\nval c = Ky(n + 1)\nm.put(Ky(n + 1), 1)\nm.put(c, 2)\nval z = m.copy()",
    "k twice temp2": "var m: Map[Ky, Int] = Map()\nval c = Ky(n + 1)\nm.put(c, 2)\nm.put(Ky(n + 1), 1)\nval z = m.copy()",
    "k two": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nm.put(Ky(n + 2), 1)\nval z = m.copy()",
    "k remove": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nm.remove(Ky(n + 1))\nval z = m.copy()",
    "k remove other": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nm.remove(Ky(n + 2))\nval z = m.copy()",
    "k both": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nval z = m.copy()",
    "k both for": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nfor (k, v) in m { val q = k }",
    "k get": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nval z = m.get(Ky(n + 1))",
    "k values": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nval z = m.values()",
    "k keys keep": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nval z = m.keys()\nval y = z[0]",
    "k take": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.take()\nval y = z.copy()",
    "k for body": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nm.put(Ky(n + 2), 1)\nfor (k, v) in m { ev(n + 3) }",
    "k both two": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nm.put(Ky(n + 3), Cp(n + 4))\nval z = m.copy()",
    "opt field copy": "val y = Bo(mop(n)).o.copy()",
    "enum field copy": "val y = Be(E.B(Cp(n + 1))).e.copy()",
    "enum field": "val y = Be(E.B(Cp(n + 1))).e",
    "tuple field copy": "val y = Bt((Cp(n + 1), 1)).t.copy()",
    "k clear": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nm.clear()\nval y = m.copy()",
    "k find": "var m: Map[Ky, Cp] = Map()\nm.put(Ky(n + 1), Cp(n + 2))\nval z = m.find(Ky(n + 1))\nval y = m.find(Ky(n + 3))",
    "k get_or": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.get_or(Ky(n + 1), 2)",
    "k copy twice": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nval z = m.copy()\nval y = z.copy()",
    "k for keep": "var m: Map[Ky, Int] = Map()\nm.put(Ky(n + 1), 1)\nfor (k, v) in m { val z = k }",
    "s for keep": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nfor k in m { val z = k }",
    "s two": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nm.add(Ky(n + 2))\nval z = m.copy()",
    "s remove": "val c = Ky(n + 1)\nvar m: Set[Ky] = Set()\nm.add(c)\nm.remove(c)\nval z = m.copy()",
    "s copy twice": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nval z = m.copy()\nval y = z.copy()",
    "s add named copy": "val c = Ky(n + 1)\nvar m: Set[Ky] = Set()\nm.add(c)\nval z = m.copy()",
    "s arg": "var m: Set[Ky] = Set()\nm.add(Ky(n + 1))\nval z = slen(m)",
}

# Shapes that are not followed: none.
LEFT = ()

BLOCK = """copy {
        self.g += 1
        ev(self.k % 190 * 4 + self.g)
    }"""


def head():
    text = value.HEAD + MORE_HEAD
    text, blocks = re.subn(r"copy \{ ev\(self\.k\) \}", lambda _: BLOCK, text)
    text, inits = re.subn(r"(object \w+(?: impl \w+)? \{\n    var k: Int\n)    init\(k: Int\) \{ self\.k = k \}",
                          r"\1    var g: Int\n    init(k: Int) {\n        self.k = k\n        self.g = 0\n    }", text)
    if blocks != inits:
        sys.exit("a type with a block has no count of its copies")
    return text


def pages_of(ironc, tmp, shapes):
    """The pages that each shape writes when it runs."""
    text = 'func ev(n: Int) { print("{n} ") }\n' + head()
    for i, body in enumerate(shapes.values()):
        text += "func shape%d(n: Int, i: Int) {\n%s}\n" % (i, value.indent(body, 4))
    text += "func main() {\n" + "".join('    shape%d(0, 0)\n    println("")\n' % i for i in range(len(shapes))) + "}\n"
    path = os.path.join(tmp, "all.iron")
    with open(path, "w") as f:
        f.write(text)
    code, out = value.call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if code:
        sys.exit("the shapes do not build:\n" + out[:4000])
    code, out = value.call([path + ".out"])
    lines = out.split("\n")
    if code or len(lines) < len(shapes):
        sys.exit("the shapes do not run:\n" + out[-2000:])
    return dict(zip(shapes, [sorted(set(map(int, x.split()))) for x in lines]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    shapes = dict(value.SHAPES)
    shapes.update(MORE)
    start = """object Page {
    var n: Int
    init() { self.n = 0 }
}
var pages = [%s]
func hit(p: shared Page) { p.n += 1 }
func ev(n: Int) { hit(pages[n]) }
""" % ", ".join(["shared Page()"] * PAGES) + head()
    with tempfile.TemporaryDirectory() as tmp:
        pages = pages_of(ironc, tmp, shapes)
        cells = []
        for name, body in shapes.items():
            others = [p for p in range(PAGES) if p not in pages[name]]
            for beside, want in [([p], True) for p in pages[name]] + [(others, False)]:
                text = start + "func main() {\n    for i in range(2) parallel {\n        val n = 0\n        if i == 0 {\n%s        } else {\n%s        }\n    }\n}\n" % (
                    value.indent(body, 12), "".join("            ev(%d + i)\n" % (p - 1) for p in beside))
                cells.append((name, text, want, beside))

        def one(at):
            name, text, want, beside = cells[at]
            is_refused, out = value.refused(ironc, os.path.join(tmp, "c%d.iron" % at), text)
            if is_refused is None:
                return name, "another error: " + out[:600]
            if is_refused and not want:
                return name, "a copy that is not made: " + out[:600]
            return (name, "page %d is written, and that is accepted" % beside[0]) if want and not is_refused else None

        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(one, range(len(cells))) if b]
    silent = {name for name, why in bad if why.startswith("page ")}
    bad = [b for b in bad if not (b[0] in LEFT and b[1].startswith("page "))]
    bad += [(name, "in LEFT and followed: take it off") for name in LEFT if name not in silent and pages[name]]
    for name, why in bad:
        print("%s: %s" % (name, why))
    copying = sum(1 for p in pages.values() if p)
    print("turn_copy_order_matrix %s: %d shapes that copy and %d that do not, %d loops, %d wrong"
          % ("FAILED" if bad else "OK", copying, len(pages) - copying, len(cells), len(bad)))
    return 1 if bad or copying < 250 else 0   # a table that lost its shapes must not pass


if __name__ == "__main__":
    sys.exit(main())
