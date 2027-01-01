#!/usr/bin/env python3
"""Long loops of `main` that lend, call themselves, run stages and fill maps,
against the program that is run (#4030).

Each program changes globals in a loop that is too long to be followed node by
node, and what they come to decides which element the turns of a parallel `for`
write. The program is run for the number. Then `ironc check --borrow-check=off`
must accept one whose turns keep apart when that is the number (`own`), and one
whose turns meet when it is another one (`other`): else a wrong number was
believed. The one whose turns meet when it is the number (`race`) is counted
when it is refused; not each is, since not each loop is followed.

A part of the programs calculates in the narrow whole number types, with shifts,
divisions and conversions of numbers of either sign. Another
has values with drop and copy blocks, enums, functions in fields, loops over a
map, and places that are led to by a call which writes.

Usage: turn_carry_fuzz.py IRONC WORKDIR [--seed N] [--count N] [--jobs N]
"""
import argparse
import concurrent.futures
import os
import random
import re
import shutil
import subprocess
import sys

HEAD = """import atomic
object Page { var n: Int
    init() { self.n = 0 } }
val pages: [shared Page] = [shared Page(), shared Page(), shared Page(), shared Page()]
val COUNT = AtomicInt.new(0)
func put(p: shared Page) { p.n += 1 }
"""

DECLS = """
object Acc { var t: Int
    var u: Int
    init() { self.t = 0
        self.u = 1 }
    init of(k: Int) { self.t = k
        self.u = k % 7 }
    func add(k: Int) { self.t = (self.t * 3 + k) % 1009 }
    readonly func ask(k: Int) -> Int { return self.t + self.u * k }
    static func made(k: Int) -> Acc { var a = Acc()
        a.add(k)
        return a } }
nocopy object One { var n: Int
    init(k: Int) { self.n = k }
    func go(k: Int) -> Int { self.n = (self.n * 5 + k) % 211
        return self.n } }
enum Kind { Red, Green }
object Tag { var kind: Kind
    var h: shared Acc?
    var n: Int
    init(k: Int) { self.kind = Kind.Red
        self.h = null
        self.n = k } }
var G = Acc()
var GS = shared Acc()
var NG = One(3)
var N = 1
var GX = [1, 2, 3, 4]
var F4: [Int; 4] = [5, 6, 7, 8]
var MI: Map[Int, Int] = Map()
var MO: Map[Int, Acc] = Map()
var MH: Map[Int, shared Acc] = Map()
var MS: [Map[Int, Int]] = [Map(), Map()]
var AL = [Acc(), Acc(), Acc()]
var GR = [[1], [2, 3]]
val GT = shared Acc()
func unsure(k: Int) -> Int { return Int(Float(k) * 0.0 + 3.7) }
func bump() -> Int { N = (N * 3 + 1) % 997
    return N % 50 }
func stir(k: Int) -> Int { G.add(k)
    GX[k & 3] = G.t % 90
    return k % 5 }
func read(a: Acc, k: Int) -> Int { return a.t + k }
func lent(a: Acc, k: Int) -> Int { G.t = k % 100
    return a.t + G.u }
func held(a: One, k: Int) -> Int { NG.n = k % 60
    return a.n }
func rec(k: Int) -> [Int] { if k <= 0 { return [N % 9] }
    var xs = rec(k - 1)
    xs.push(k + xs[0])
    return xs }
func reca(k: Int) -> Acc { if k <= 0 { return G }
    var a = reca(k - 1)
    a.add(k)
    return a }
func twice(k: Int) -> Int { return k * 2 - 3 }
func over(xs: [Int], by: Int) -> Int { return xs.map(func(x: Int) -> Int { return x * by }).sum() }
"""

END = "(G.t + G.u * 3 + GS.t * 5 + GT.t * 23 + GR[0].len() + GR[1].len() * 29 + GR[1][0] + NG.n * 7 + N * 11 + GX[0] + GX[1] * 13 + GX[2] * 17 + GX[3] * 19 + F4[0] + F4[1] * 3 + F4[2] * 5 + F4[3] * 7 + " \
      "MI.len() + MI.values().sum() + MI.keys().sum() * 3 + MO.len() + MH.len() + MS[0].len() + MS[1].values().sum() + AL[0].t + AL[1].t * 3 + AL[2].u + t) % 100003"


class Body:
    def __init__(self, rnd):
        self.rnd, self.count = rnd, 0

    def small(self):
        """A number that is not negative."""
        r = self.rnd
        return r.choice(["k", "k", "N", "G.t", "GS.t", "GX[k & 3]", "F4[k & 3]", "AL[k % 3].t", "NG.n", str(r.randrange(1, 40)), "(k + N)", "MI.len()"])

    def number(self, depth=0):
        r = self.rnd
        if depth > 1 or r.random() < 0.3:
            return self.small()
        a, b = self.number(depth + 1), self.number(depth + 1)
        return r.choice([
            "(%s + %s) %% 1000" % (a, b), "(%s * %d) %% 911" % (a, r.randrange(2, 9)), "read(G, stir(%s))" % self.small(), "read(G, %s)" % b, "lent(G, %s)" % a,
            "held(NG, %s)" % a, "rec(%s %% 4).sum()" % self.small(), "over(GX, %d)" % r.randrange(1, 5), "bump()",
            "GX.map(func(x: Int) -> Int { return x + %s }).sum()" % self.small(), "GX.filter(func(x: Int) -> Bool { return x > %d }).len()" % r.randrange(60),
            "GX.map(twice).sum()", "F4.map(func(x: Int) -> Int { return x * %d }).sum()" % r.randrange(4), "MI.values().sum() %% 1000", "MI.keys().len()",
            "MI.get_or(%s %% 6, %d)" % (self.small(), r.randrange(9)), "G.ask(bump())", "GX.reduce(%s, func(a: Int, x: Int) -> Int { return (a * 3 + x) %% 1000 })" % self.small(),
            "((%s - %s) >> %d) & 63" % (a, b, r.randrange(5))]).replace("%%", "%")

    def statement(self):
        r = self.rnd
        self.count += 1
        v, a, b, s = "v%d" % self.count, self.number(), self.number(1), self.small()
        return r.choice([
            ["t = (t * 3 + %s) %% 1000" % a], ["GX[%s & 3] = %s" % (s, a)], ["GX[k & 3] += bump()"], ["GX[N & 3] = (GX[%s & 3] + bump()) %% 500" % s],
            ["G.t += stir(%s)" % s, "G.t = G.t %% 1000"], ["AL[k %% 3].t += bump()", "AL[k %% 3].t = AL[k %% 3].t %% 700"], ["AL[%s %% 3].add(%s)" % (s, a)],
            ["val %s = rec(%s %% 5)" % (v, s), "t = (t + %s.sum() * %s.len()) %% 1000" % (v, v)], ["val %s = reca(%s %% 5)" % (v, s), "t = (t * 3 + %s.t) %% 1000" % v],
            ["GX.forEach(func(x: Int) { GX[(x + k) & 3] = (x + %s) %% 80" % s, "    G.add(x) })"], ["GX.forEach(func(x: Int) { t = (t + x * %d) %% 1000 })" % r.randrange(5)],
            ["for x in GX { GX[%s & 3] = (x + k) %% 70" % s, "    t = (t * 3 + x) %% 1000 }"], ["for x in F4 { F4[(x + k) & 3] = (x + %s) %% 70" % s, "    t = (t * 3 + x) %% 1000 }"],
            ["val %s = GX.map(func(x: Int) -> Int { GX[(x + 1) & 3] = (x + k) %% 60" % v, "    return x + 1 })", "t = (t * 3 + %s[1]) %% 1000" % v],
            ["val %s = GX.filter(func(x: Int) -> Bool { GX[k & 3] = (x + %s) %% 60" % (v, s), "    return x %% 3 != 0 })", "t = (t * 3 + %s.sum()) %% 1000" % v],
            ["MI.put(%s %% 6, %s)" % (s, a)], ["if %s %% 5 == 0 { MI.remove(k %% 6) }" % s], ["for (a, b) in MI { t += a * b + %s }" % self.small(), "t = t %% 1000"],
            ["for a in MI.keys() { if a > %d { N += a } else { N -= 1 } }" % r.randrange(5), "N = (N & 1023)"], ["for b in MI.values() { G.u += 1 }", "G.u = G.u %% 50"],
            ["MO.put(%s %% 4, G)" % s], ["MO.put(%s %% 4, Acc.of(%s))" % (s, b)], ["MO.put(%s %% 4, Acc.made(k))" % s, "G.add(MO.get(%s %% 4).t)" % s] if s == "k" else ["MO.put(1, Acc.made(k))", "G.add(MO.get(1).t)"],
            ["MH.put(%s %% 3, GS)" % s, "GS.add(%s)" % b], ["MH.put(1, GS)", "MH.get(1).add(%s)" % b], ["MS[%s & 1].put(k %% 4, %s)" % (s, a)],
            ["val %s = Acc.of(%s)" % (v, a), "t = (t + %s.ask(3)) %% 1000" % v], ["var %s = One(%s)" % (v, s), "t = (t + %s.go(k)) %% 1000" % v], ["NG.go(%s)" % a],
            ["val %s = Tag(%s)" % (v, a), "t = (t + %s.n) %% 1000" % v], ["val %s = F4" % v, "F4[k & 3] = %s[(k + 1) & 3] + 1" % v, "F4[0] = F4[0] %% 100"], ["F4 = [k %% 9, F4[0], %s %% 9, F4[2] %% 50]" % s],
            ["val %s = func(x: Int) -> Int { return (x + %s) %% 100 }" % (v, r.choice(["k", "N", "G.t", "7"])), "t = (t * 3 + %s(%s(k))) %% 1000" % (v, v)],
            self.counted(v, a), self.counted(v, a), self.counted(v, a), self.unsure(s), self.unsure(s),
            ["val %s = func(x: Int) { t = (t + x) %% 1000" % v, "    G.add(x) }", "%s(%s)" % (v, b)],
        ])

    def counted(self, v, a):
        """A function of the round that counts, in an index, a key or an argument."""
        r = self.rnd
        f, n = "f" + v, "n" + v
        return ["var %s = %d" % (n, r.randrange(3)), "val %s = func() -> Int { %s += %d" % (f, n, r.randrange(1, 3)), "    return %s }" % n] + r.choice([
            ["GX[%s() & 3] += %s" % (f, r.choice(["1", f + "()"]))], ["AL[%s() %% 3].t += 1" % f], ["GR[%s & 1].push(%s() %% 50)" % (n, f), "if GR[0].len() > 40 { GR[0].clear() }"],
            ["MS[%s & 1].put(%s(), k)" % (n, f)], ["if MS[%s & 1].has(%s()) { t += 1 }" % (n, f)], ["t = (t + read(G, %s()) + GX[%s & 3] + %s()) %% 1000" % (f, n, f)],
            ["GX[%s & 3] = %s() + %s" % (n, f, n)], ["%s += %s()" % (n, f), "t = (t + %s) %% 1000" % n], ["GR[%s & 1][0] = %s()" % (n, f), "t = (t + GR[%s & 1][0]) %% 1000" % n],
            ["GX[[1, 2].map(func(x: Int) -> Int { %s += x" % n, "    return %s }).sum() & 3] += 1" % n], ["t = (t + GX[%s & 3] * %s() + %s) %% 1000" % (n, f, a)]])

    def unsure(self, s):
        """A condition that is not known: what the loop leaves is not, and nothing else may be believed."""
        return self.rnd.choice([
            ["MH.put(1, GS)", "MH.get(1).add(1)", "if k > 900 { if unsure(k) == 3 { MH.put(1, GT) } }"], ["if unsure(k) == 3 { MO.put(%s %% 4, G) }" % s],
            ["if unsure(k) == 3 { GX[k & 3] = 7 }"], ["AL[unsure(k) %% 3].add(k)"], ["if unsure(k) == 3 { MS[k & 1].put(2, 3) }"], ["GX[unsure(k)] = %s %% 80" % s]])

    def text(self):
        r, out = self.rnd, []
        for _ in range(r.randrange(2, 6)):
            lines = [x.replace("%%", "%") for x in self.statement()]
            if r.random() < 0.25:
                lines = ["if %s %% %d != 1 {" % (self.small(), r.randrange(2, 5))] + ["    " + x for x in lines] + ["}"]
            out += [x.replace("%%", "%") for x in lines]
        return "".join("        %s\n" % x for x in out)


WHOLE = {"Int8": 8, "Int16": 16, "Int32": 32, "Int": 64, "UInt8": 8, "UInt16": 16, "UInt32": 32, "UInt64": 64}


def narrow(rnd):
    """(declarations, body of `main`, the number)"""
    t = rnd.choice(sorted(WHOLE))
    bits, sign = WHOLE[t], t[0] == "I"
    low, high = (-(1 << (bits - 1)) + 1, (1 << (bits - 1)) - 1) if sign else (0, (1 << min(bits, 63)) - 1)

    def one():
        return rnd.choice([low, high, rnd.randint(low, high), rnd.randint(max(low, -9), 9)])

    def what(depth):
        if not depth:
            return rnd.choice("abc")
        x, y = what(depth - 1), what(depth - 1)
        return rnd.choice(["(%s %s %s)" % (x, rnd.choice("+-*&|^+*"), y)] * 4 + ["(~%s)" % x, "(-%s)" % x if sign else "(~%s)" % x, "(%s %s g%d)" % (x, rnd.choice(["<<", ">>"]), rnd.randrange(3)),
                           "(%s %s gz)" % (x, rnd.choice("/%"))])
    decls = "".join("var g%s: %s = %d\n" % (n, t, one()) for n in "abc")
    decls += "var gz: %s = %d\n" % (t, rnd.choice([1, 3, 7, high] + ([-1, -2, -5] if sign else [])))
    decls += "".join("var g%d: %s = %d\n" % (n, t, min(k, 120)) for n, k in enumerate((rnd.randrange(bits), bits, bits + rnd.randrange(9))))
    to = rnd.choice(sorted(WHOLE))
    code = "    var a = ga\n    var b = gb\n    var c = gc\n    for k in range(%d) {\n        a = %s\n        b = b + c\n        c = c ^ a\n    }\n" % (rnd.choice([1, 3, 6001]), what(3))
    return decls, code + "    val q = %s(a ^ b)\n" % to, "q"


FIXED = """
object Ob { var n: Int
    init(n: Int) { self.n = n } }
object Has { var a: [Int; 4]
    var o: [Ob; 3]
    var r: [[Int; 2]; 2]
    var ys: [Int]
    init() { self.a = [1, 2, 3, 4]
        self.o = [Ob(1), Ob(2), Ob(3)]
        self.r = [[1, 2], [3, 4]]
        self.ys = [1, 2, 3, 4] } }
var FA: [Int; 4] = [1, 2, 3, 4]
var OB: [Ob; 3] = [Ob(1), Ob(2), Ob(3)]
var RW: [[Int; 2]; 2] = [[1, 2], [3, 4]]
var YS = [1, 2, 3, 4]
var HG = Has()
val HS = shared Has()
"""


def fixed(rnd):
    """Lists of a fixed length are gone over as they were, by whatever name an
    element is written: by its own, by a `var` number, or in an object of it."""
    at = rnd.choice(["", "HG.", "HS."])
    name = {k: at + (k.lower() if k != "FA" and k != "OB" and k != "RW" else {"FA": "a", "OB": "o", "RW": "r"}[k]) if at else k for k in ("FA", "OB", "RW", "YS")}
    lent = rnd.choice(["%s[%d]" % (name["FA"], rnd.randrange(4)), "%s[%d].n" % (name["OB"], rnd.randrange(3)), "%s[%d][%d]" % (name["RW"], rnd.randrange(2), rnd.randrange(2)),
                       "%s[%d]" % (name["YS"], rnd.randrange(4))])

    def number():
        return rnd.choice(["k", "s", "q", "%s[k & 3]" % name["FA"], "%s[k %% 3].n" % name["OB"], "%s[k & 1][1]" % name["RW"], "%s[k & 3]" % name["YS"], str(rnd.randrange(60))])

    def write():
        to = rnd.choice(["s", "s", "%s[%d]" % (name["FA"], rnd.randrange(4)), "%s[%d].n" % (name["OB"], rnd.randrange(3)), "%s[%d][0]" % (name["RW"], rnd.randrange(2)),
                         "%s[%d]" % (name["YS"], rnd.randrange(4))])
        return rnd.choice(["%s = (%s + %s) %% 101" % (to, number(), number()), "%s = (%s * 3 + %s) %% 97" % (to, to, number())])

    def goes_over():
        over, x = rnd.choice([(name["FA"], "x"), (name["FA"], "x"), (name["OB"], "x.n"), (name["RW"], "x[%d]" % rnd.randrange(2)), (name["YS"], "x"), ("ys", "x")])
        lines = [write() for _ in range(rnd.randrange(1, 3))] + ["q = (q * 7 + %s) %% 1009" % x]
        rnd.shuffle(lines)
        if x == "x" and rnd.random() < 0.4:
            return ["%s.forEach(func(x: Int) { %s" % (over, lines[0])] + ["    " + l for l in lines[1:]] + ["})"]
        return ["for x in %s { %s" % (over, lines[0])] + ["    " + l for l in lines[1:]] + ["}"]

    lines = []
    for _ in range(rnd.randrange(1, 4)):
        lines += goes_over() if rnd.random() < 0.7 else [write()]
    by = rnd.choice(["ys", "var ys"])
    body = "".join("        %s\n" % l for l in lines)
    decls = FIXED + "func go(var s: Int, %s: [Int; 4]) -> Int {\n    var q = 0\n    for k in range(%d) {\n%s    }\n    return q * 3 + s + ys[3] }\n" % (by, rnd.choice([1, 2, 5, 3001]), body)
    end = "(z + %s)" % " + ".join("%s * %d" % (x, 3 + 2 * i) for i, x in enumerate([
        "%s[%d]" % (name["FA"], i) for i in range(4)] + ["%s[%d].n" % (name["OB"], i) for i in range(3)] + ["%s[%d][0]" % (name["RW"], i) for i in range(2)] + ["%s[%d]" % (name["YS"], i) for i in range(4)]))
    return decls, "    val z = go(%s, %s)\n" % (lent, name["FA"]), end


ENDING = """
enum Col { Red, Green, Blue }
var ENDS = 1
var CV = Col.Red
object En { var n: Int
    init(k: Int) { self.n = k }
    init twice(k: Int) { self.n = k * 2 }
    func add(k: Int) -> Int { self.n = (self.n * 3 + k) % 91
        return self.n }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object Cy { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 } }
object Bo { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 }
    drop { ENDS = (ENDS * 7 + self.n) % 1009 } }
nocopy object No { var n: Int
    init(k: Int) { self.n = k }
    drop { ENDS = (ENDS + self.n * 2) % 1009 } }
object Fu { val f: func(Int) -> Int
    var c: Col
    var n: Int
    init(f: func(Int) -> Int, n: Int) { self.f = f
        self.c = Col.Green
        self.n = n }
    func go(k: Int) { self.n = self.f(self.n + k) % 97
        match self.c {
            Col.Red -> { self.c = Col.Blue }
            Col.Green -> { self.n += 1 }
            else -> { self.c = pick(k) } } } }
object Fi { var a: [Int; 3]
    init() { self.a = [1, 2, 3] } }
func pick(k: Int) -> Col { if k % 3 == 0 { return Col.Red }
    if k % 5 < 2 { return Col.Green }
    return Col.Blue }
func num(c: Col) -> Int { match c {
        Col.Red -> { return 1 }
        Col.Green -> { return 20 }
        Col.Blue -> { return 300 } } }
func dbl(k: Int) -> Int { return k * 2 + 1 }
func ask(k: Int) -> Int { return k + ENDS % 7 + F3[0] }
func app(f: func(Int) -> Int, k: Int) -> Int { return f(k) + f(k + 1) }
func see(d: En, k: Int) -> Int { return d.n + k }
func seen(d: En, k: Int) -> Int { ENDS = (ENDS + k) % 1009
    return d.n + ENDS }
func tick() -> Int { F3[0] = (F3[0] + 1) % 3
    return F3[0] }
func made(k: Int) -> En { val x = En(k % 11)
    return En(x.n + 1) }
func early(k: Int) -> Int { val a = En(k % 7)
    if k % 3 == 0 { return ENDS + a.n }
    val b = Bo(k % 5)
    for j in range(3) { val c = En(j)
        if j == k % 4 { return ENDS * 2 + b.n } }
    return ENDS % 50 }
func total(var n: Int, m: Map[Int, Int], k: Int) { for (a, b) in m { n += a * b + k } }
var F3: [Int; 3] = [0, 1, 2]
var FU = Fu(dbl, 1)
val FH = shared Fu(ask, 2)
val FI = shared Fi()
var MM: Map[Int, Int] = Map()
var L3 = [3, 4, 5]
var RO = [[1], [2, 3]]
"""


def ending(rnd):
    """Values with drop and copy blocks, enums and `match`, functions in fields,
    loops over a map, and places that are led to by a call which writes."""
    count = [0]

    def number(depth=0):
        if depth > 1 or rnd.random() < 0.4:
            return rnd.choice(["k", "ENDS", "t", "FU.n", "FH.n", "F3[k % 3]", "L3[k % 3]", "FI.a[k % 3]", "num(CV)", "MM.len()", str(rnd.randrange(1, 9))])
        a, b = number(depth + 1), number(depth + 1)
        return rnd.choice(["(%s + %s)" % (a, b), "(%s * 3 + %s) % 211" .replace("% 211", "%% 211") % (a, b), "num(pick(%s))" % a, "app(dbl, %s % 90)".replace("% 90", "%% 90") % a, "app(ask, k % 9)",
                           "FU.f(%s %% 50)" % a, "FH.f(k % 50)", "tick()", "early(k % 40)", "FU.n * tick()", "tick() * F3[0]"])

    def block(depth, names):
        lines = []
        for _ in range(rnd.randrange(1, 4)):
            count[0] += 1
            v, a = "v%d" % count[0], number()
            kinds = [["t = (t * 3 + %s) %% 1000" % a]] * 2 + [
                ["val %s = En(%s %% 13)" % (v, a)], ["var %s = En.twice(%s %% 13)" % (v, a), "t += %s.add(k)" % v], ["val %s = Bo(%s %% 13)" % (v, a), "val %sb = %s" % (v, v), "t += %sb.n" % v],
                ["val %s = Cy(%s %% 13)" % (v, a), "var %sb = %s" % (v, v), "%sb.n += 1" % v, "t += %sb.n * %s.n" % (v, v)], ["val %s = No(%s %% 13)" % (v, a), "t += %s.n" % v],
                ["val %s = En(%s %% 13)" % (v, a), "t += see(%s, ENDS)" % v], ["val %s = En(%s %% 13)" % (v, a), "t += seen(%s, k %% 5) + %s.n" % (v, v)],
                ["val %s = made(k)" % v, "t += %s.n" % v], ["CV = pick(%s)" % a], ["FU.go(k)"], ["FH.go(%s %% 30)" % a], ["FU.c = pick(k)"],
                ["F3[tick()] = %s %% 3" % a], ["L3[tick()] = %s %% 60" % a], ["L3[F3[1] % 3] = (L3[0] + k) % 60"], ["L3[tick()] += F3[0]"], ["RO[k & 1].push(tick())", "if RO[1].len() > 30 { RO[1].clear() }", "if RO[0].len() > 30 { RO[0].clear() }"],
                ["for x in F3 { F3[k % 3] = (x + k) % 3", "    t = (t * 3 + x) % 1000 }"], ["for x in FI.a { FI.a[1] = (x + k) % 40", "    t = (t * 3 + x) % 1000 }"],
                ["MM.put(k %% 5, %s %% 30)" % a], ["for (a, b) in MM { t = (t + a * b) % 1000 }"], ["var %s = 0" % v, "for b in MM.values() { if b > %s { %s = b } }" % (v, v), "t += %s" % v],
                ["for b in MM.keys() { L3[1] ^= b + 1 }"], ["total(t, MM, k % 3)"], ["for (a, b) in MM { FU.n += b }", "FU.n = FU.n % 97"], ["for (a, b) in MM { t = t * 2 + b }", "t = t % 1000"], ["for (a, b) in MM { L3[2] = b }"],
                ["t += [1, k % 7].map(func(x: Int) -> Int { val e = En(x)", "    return e.n + ENDS % 9 }).sum()"]]
            if depth < 2:
                kinds += [["if %s %% %d == 0 {" % (a, rnd.randrange(2, 4))] + ["    " + x for x in block(depth + 1, names)] + ["}"]] * 3
                kinds += [["for j%s in range(%d) {" % (v, rnd.randrange(1, 4))] + ["    " + x for x in block(depth + 1, names)] + (["    if j%s == k %% 3 { %s }" % (v, rnd.choice(["break", "continue"]))] if rnd.random() < 0.5 else []) + ["    val %s = En(j%s)" % (v, v)] + ["}"]] * 2
                kinds += [["match %s {" % what] + ["    %s -> {" % arm] + ["        " + x for x in block(depth + 1, names)] + ["    }", "    else -> { t += 1 } }"] for what, arm in (("CV", "Col.Red"), ("pick(k)", "Col.Green"), ("k % 4", "2"), ("%s % 3 - 1" .replace("% 3", "%% 3") % a, "-1"))]
            lines += rnd.choice(kinds)
        return lines
    body = "".join("        %s\n" % l for l in block(0, []))
    end = "((ENDS + t * 3 + FU.n * 5 + FH.n * 7 + num(CV) + num(FU.c) * 11 + num(FH.c) * 13 + F3[0] + F3[1] * 17 + F3[2] * 19 + L3.sum() * 23 + L3[1] * 29 + FI.a[1] + MM.values().sum() + RO[0].len() * 31 + RO[1].sum()) % 100003)"
    return ENDING, "    var t = 0\n    for k in range(%d) {\n%s        t = t %% 1000\n    }\n" % (rnd.choice([3, 1500, 3001]), body), end


def program(seed):
    rnd = random.Random("carry%d" % seed)
    if seed % 8 == 5:
        return fixed(rnd)
    if seed % 4 == 0:
        return narrow(rnd)
    if seed % 8 in (3, 6):
        return ending(rnd)
    rounds = rnd.choice([1500, 2003, 3001]) if rnd.random() < 0.9 else rnd.randrange(1, 40)
    return DECLS, "    var t = 0\n    for k in range(%d) {\n%s    }\n" % (rounds, Body(rnd).text()), END


def run(command, seconds=120):
    done = subprocess.run(command, capture_output=True, text=True, timeout=seconds, errors="replace")
    return done.returncode, done.stdout + done.stderr


def judge(args):
    """(seed, is the race refused, what is wrong)"""
    ironc, workdir, seed = args
    decls, code, number = program(seed)
    folder = os.path.join(workdir, "carry%d" % seed)
    os.makedirs(folder, exist_ok=True)

    def write(name, ask, turn):
        path = os.path.join(folder, name + ".iron")
        with open(path, "w") as f:
            f.write(HEAD + decls + "func turn(i: Int) {\n    %s\n}\nfunc main() {\n%s    %s\n    for i in range(4) parallel { turn(i) }\n}\n" % (turn, code, ask))
        return path

    code_, text = run([ironc, "build", "--borrow-check=off", write("run", 'println("COMES TO {%s}")' % number, "put(pages[i])"), "-o", os.path.join(folder, "run")])
    if code_:
        return seed, False, "seed %d does not build:\n%s" % (seed, text[:1500])
    code_, text = run([os.path.join(folder, "run")])
    found = re.search(r"COMES TO (-?\d+)", text)
    if code_ or not found:
        return seed, None, None   # (it stops: an overflowed division, an index)
    if int(found.group(1)) > 2 ** 63 - 1:
        return seed, None, None
    meets, apart = "put(pages[i / 4])", "put(pages[i])"
    turn = "if COUNT.get() == 1 { %s } else { %s }"
    ask = "if (%s) %s %s { COUNT.set(1) }"
    for name, equal, one, other in (("own", "==", apart, meets), ("other", "!=", meets, apart)):
        code_, text = run([ironc, "check", "--borrow-check=off", write(name, ask % (number, equal, found.group(1)), turn % (one, other))])
        if code_:
            return seed, False, "seed %d (%s): another number than %s is believed:\n%s" % (seed, name, found.group(1), text[:900])
    code_, text = run([ironc, "check", "--borrow-check=off", write("race", ask % (number, "==", found.group(1)), turn % (meets, apart))])
    if code_ and "E0380" not in text:
        return seed, False, "seed %d (race): refused for something else:\n%s" % (seed, text[:900])
    shutil.rmtree(folder)
    return seed, code_ != 0, None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ironc")
    ap.add_argument("workdir")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=40)
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    os.makedirs(a.workdir, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        got = list(pool.map(judge, [(os.path.abspath(a.ironc), a.workdir, seed) for seed in range(a.seed, a.seed + a.count)]))
    wrong = [x[2] for x in got if x[2]]
    for w in wrong:
        print(w)
    ran, told = sum(1 for x in got if x[1] is not None), sum(1 for x in got if x[1])
    if not wrong and told * 2 < ran:
        wrong.append("")
        print("only %d of %d are followed" % (told, ran))
    print("turn_carry_fuzz %s: %d programs, %d stopped, %d races refused, %d wrong" % ("FAILED" if wrong else "OK", len(got), len(got) - ran, told, len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
