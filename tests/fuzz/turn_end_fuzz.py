#!/usr/bin/env python3
"""Random functions that make, lend, move, replace and drop values with a
`drop` block (#3879).

Each function writes what happens, in order, into one number, as the shapes of
tests/integration/turn_end_matrix.py do, and is judged as they are: the number
comes from a run, and a build without the checker that refuses the correct
program has another one. What the pass does not follow is counted only.

Usage: turn_end_fuzz.py IRONC WORKDIR FIRST COUNT [-jN]
"""
import concurrent.futures
import os
import random
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "integration"))
import turn_end_matrix as ends  # noqa: E402

FUNCTIONS = 60
LATER = 30      # and so many more with the kinds of #3901
MORE = """object N { val c: shared Log
    val k: Int
    val s: String
    init(c: shared Log, k: Int) { self.c = c
        self.k = k
        self.s = "abcdefgh".substring(0, (k % 4 + 4) % 4 + 1) }
    readonly func name() -> String { return self.s }
    drop { self.c.add(self.k + 200) } }
object P { val n: N
    val h: H
    val at: Int }
func text(c: shared Log, s: String, k: Int) -> Int { c.add(504)
    return s.len() * 10 + k }
func good(c: shared Log, k: Int) -> Result[Int, Int] { c.add(505)
    if k % 4 == 0 { return Result.Err(k) }
    return Result.Ok(k) }
func has(e: En, c: shared Log) -> D { match e { En.Has(d) -> { return d }
        En.Two(a, b) -> { return b }
        En.No -> { return D(c, 6) } }
    return D(c, 7) }
func first(m: Map[Int, D], c: shared Log) -> D { for (k, v) in m { return v }
    return D(c, 8) }
func call(f: func() -> Int) -> Int { return f() }
func poly(s: Sh) -> Int { match s { S1(y) -> { return y.k }
        else -> {} }
    return 0 }
object S0 impl Sh { val c: shared Log
    val k: Int
    readonly func id() -> Int { return self.k + 1 }
    drop { self.c.add(self.k + 600) } }
object SA impl Sh { val k: Int
    init(c: shared Log, k: Int) { self.k = k }
    readonly func id() -> Int { return self.k + 2 } }
func many(c: shared Log, xs: [Sh]) -> [Sh] { c.add(xs.len())
    return xs.copy() }
func long(a: Int, b: Int) -> Int { var t = a
    for k in range(700) { if t % 3 == 0 { t += k } else { t = (t * 7 - b) % 10007 } }
    return t }
func wherei(xs: [Int], x: Int) -> Int { val v = xs.view()
    val at = v.index_of(x)
    if at == null { return 9 }
    return at }
func wheref(xs: [Float], x: Float) -> Int { val v = xs.view()
    val at = v.index_of(x)
    if at == null { return 9 }
    return at }
func wheres(xs: [String], x: String) -> Int { if xs.contains(x) { return 1 }
    return 2 }
"""
KINDS = ("int", "d", "vard", "u", "ds", "sh", "varsh", "hs", "en", "opt", "tup", "f", "m", "xs", "h")


class Gen:
    def __init__(self, rng, wide=False, later=False):
        self.later = later
        self.wide = wide     # (more kinds, of which more are left)
        self.r = rng
        self.n = 0
        self.scopes = [{k: [] for k in KINDS}]
        self.len = {}      # of a list: how many it surely has
        self.fixed = []     # what a loop goes over
        self.loops = 0
        self.lines = []
        self.tab = 0

    def new(self):
        self.n += 1
        return "v%d" % self.n

    def put(self, line):
        self.lines.append("    " * self.tab + line)

    def have(self, kind, name):
        self.scopes[-1][kind].append(name)

    def any(self, kind):
        all = [n for s in self.scopes for n in s[kind]]
        return self.r.choice(all) if all else None

    # ── Expressions ──

    def num(self, d):
        r = self.r
        if d <= 0 or r.random() < 0.15:
            n = self.any("int")
            return n if n and r.random() < 0.5 else str(r.randrange(1, 9))
        if self.later and r.random() < 0.2: return self.later_num(d)
        k = r.randrange(33 if self.wide else 24)
        if k == 24: return "Int(%s.k)" % self.dval(d - 1)
        if k == 25: return "(%s + %s).len()" % (self.string(d - 1), self.string(d - 1))
        if k == 26: return "text(c, %s, %s)" % (self.string(d - 1), self.num(d - 1))
        if k == 27: return "text(c, %s + %s, %s)" % (self.string(d - 1), self.string(d - 1), self.num(d - 1))
        if k == 28: return "%s.len()" % self.string(d - 1)
        if k == 29: return "poly(S1(c, %s))" % self.num(d - 1)
        if k == 30: return "S1(c, %s).id()" % self.num(d - 1)
        if k == 31: return "P(N(c, %s), H(%s, %s), 3).%s" % (self.num(d - 1), self.made(d - 1), self.made(d - 1), r.choice(("n.k", "h.d.k", "at", "n.s.len()")))
        if k < 3: return "%s.k" % self.dval(d - 1)
        if k < 6: return "see(%s)" % self.dval(d - 1, True)
        if k == 6: return "two(c, %s, %s)" % (self.num(d - 1), self.num(d - 1))
        if k == 7: return "idn(%s)" % self.num(d - 1)
        if k == 8: return "num(c, %s)" % self.num(d - 1)
        if k == 9: return "dd(%s, %s)" % (self.dval(d - 1, True), self.dval(d - 1, True))
        if k == 10: return "%s.n()" % self.made(d - 1)
        if k == 11: return "seeu(U(c, %s))" % self.num(d - 1)
        if k == 12: return "U(c, %s).k" % self.num(d - 1)
        if k == 13: return "[%s, %s][%d]" % (self.num(d - 1), self.num(d - 1), r.randrange(2))
        if k == 14: return "seesh(%s)" % self.handle(d - 1)
        if k == 15: return "%s.k" % self.handle(d - 1, True)
        if k == 16: return "min(%s, %s)" % (self.num(d - 1), self.num(d - 1))
        if k == 17: return "mkl(c, %s).len()" % self.num(d - 1)
        if k == 18: return "\"{%s}\".len()" % self.num(d - 1)
        if k == 19:
            f = self.any("f")
            return "%s()" % f if f else "g2(%s, %s)" % (self.dval(d - 1, True), self.num(d - 1))
        if k == 20:
            x = self.any("ds")
            return "%s.len()" % x if x else "K(%s).d.k" % self.made(d - 1)
        if k == 21: return "H(%s, %s).%s.k" % (self.made(d - 1), self.made(d - 1), r.choice("de"))
        return "(%s %s %s)" % (self.num(d - 1), r.choice("+-*"), self.num(d - 1))

    def string(self, d):
        r = self.r
        k = r.randrange(6)
        if k == 0: return '"x"'
        if k == 1: return '"{%s}"' % self.num(d - 1)
        if k == 2: return "N(c, %s).name()" % self.num(d - 1)
        if k == 3: return "(shared N(c, %s)).s" % self.num(d - 1)
        return "N(c, %s).s" % self.num(d - 1)

    def small(self, d):
        return "%s %% 50" % self.num(d) if self.r.random() < 0.5 else str(self.r.randrange(1, 9))

    def made(self, d):
        """A value with no name."""
        r = self.r
        if self.later and d > 0 and r.random() < 0.2: return self.copy(d)
        k = r.randrange(12 if self.wide else 9)
        if d > 0 and k == 9: return "has(%s, c)" % r.choice(("En.Has(%s)" % self.dval(d - 1), "En.Two(%s, %s)" % (self.dval(d - 1), self.dval(d - 1)), "En.No"))
        if k == 10 and self.any("m"): return "first(%s, c)" % self.any("m")
        if d <= 0 or k < 3: return "D(c, %s)" % self.small(d - 1)
        if k == 3: return "mk(c, %s)" % self.num(d - 1)
        if k == 4: return "pass(%s)" % self.dval(d - 1, True)
        if k == 5: return "D(c, %s).me()" % self.small(d - 1)
        if k == 6: return "mkl(c, %s)[%d]" % (self.num(d - 1), r.randrange(2))
        if k == 7: return "mkp(c, %s)" % self.num(d - 1)
        x = self.any("ds")
        if x and self.len.get(x, 0) > 2 and x not in self.fixed and not self.loops:
            self.len[x] -= 1
            return "%s.pop()" % x
        return "rd(c, %s)" % self.num(d - 1)

    def dval(self, d, lent=False):
        r = self.r
        k = r.randrange(8)
        x = self.any(r.choice(("d", "vard")))
        if x and k < 3: return x
        x = self.any("ds")
        if k == 3 and x and self.len.get(x, 0) > 0: return "%s[0]" % x
        x = self.any("m")
        if k == 4 and x: return "%s.get(1)" % x
        if k == 5: return "H(%s, %s).%s" % (self.made(d - 1), self.made(d - 1), r.choice("de"))
        x = self.any("h")
        if k == 6 and x: return "%s.%s" % (x, r.choice("de"))
        return self.made(d)

    def handle(self, d, read=False):
        r = self.r
        x = self.any(r.choice(("sh", "varsh")))
        if x and r.random() < 0.6: return x
        x = self.any("hs")
        if x and self.len.get(x, 0) > 0 and r.random() < 0.5: return "%s[0]" % x
        return ("mksh(c, %s)" if read else r.choice(("shared D(c, %s)", "mksh(c, %s)"))) % self.num(d - 1)

    # ── What came later (#3901): `copy()`, lists of an interface with more than
    # one type, maps of several values, views, long loops ──

    def copy(self, d):
        r = self.r
        k = r.randrange(6)
        if k == 0: return "H(%s, %s).%s.copy()" % (self.made(d - 1), self.made(d - 1), r.choice("de"))
        if k == 1: return "mkl(c, %s)[%d].copy()" % (self.num(d - 1), r.randrange(2))
        if k == 2: return "K(%s).d.copy()" % self.made(d - 1)
        return "%s.copy()" % self.dval(d - 1)

    def later_num(self, d):
        r = self.r
        k = r.randrange(9)
        if k == 0: return "%s.copy().len()" % r.choice(("mkl(c, %s)" % self.num(d - 1), "[%s, %s]" % (self.made(d - 1), self.made(d - 1))))
        if k == 1: return "seesh(%s.copy())" % self.handle(d - 1)
        if k == 2: return "idn(%s.k.copy())" % self.dval(d - 1)
        if k == 3: return "long(%s, %d)" % (self.num(d - 1), r.randrange(1000))
        if k == 4: return "wherei([%s], %s)" % (", ".join(str(r.randrange(4)) for _ in range(r.randrange(1, 5))), r.randrange(4))
        if k == 5: return "wheref([%s], %s)" % (", ".join(r.choice(("0.1", "1.5", "2.50", "-3.25")) for _ in range(r.randrange(1, 5))), r.choice(("0.1", "0.10", "2.5", "-3.25", "7.0")))
        if k == 6: return "wheres([%s], %s)" % (", ".join(r.choice(('"a"', '"b"', '"ab"')) for _ in range(r.randrange(1, 5))), r.choice(('"a"', '"b"', '"a" + "b"')))
        if k == 7: return "many(c, [%s]).len()" % ", ".join(self.shape(d - 1) for _ in range(r.randrange(1, 4)))
        return "%s.k" % self.copy(d - 1)

    def shape(self, d):
        return "%s(c, %s)" % (self.r.choice(("S1", "S1", "S0", "SA")), self.small(d))

    def later_statement(self, v):
        r = self.r
        k = r.randrange(8)
        if k == 0:
            self.put("val %s = %s" % (v, self.copy(2)))
            self.have("d", v)
        elif k == 1:
            self.put("%s" % self.copy(2))
        elif k == 2:
            self.put("var %s: Map[Int, D] = Map()" % v)
            for n in range(r.randrange(2, 6)): self.put("%s.put(%d, %s)" % (v, n, self.dval(1)))
            if r.random() < 0.5: self.put("c.add(%s.len())" % v)
        elif k == 3:
            self.put("for %s in range(%d) { if %s == %d { c.add(5) } }" % (v, r.randrange(3, 90), v, r.randrange(80)))
        else:
            n = r.randrange(1, 5)
            self.put("var %s: [Sh] = [%s]" % (v, ", ".join(self.shape(1) for _ in range(n))))
            for _ in range(r.randrange(0, 4)):
                what = r.randrange(9)
                if what == 0:
                    self.put("%s.push(%s)" % (v, self.shape(1)))
                    n += 1
                elif what == 1 and n > 1:
                    self.put("%s.pop()" % v)
                    n -= 1
                elif what == 2 and n > 1:
                    self.put("%s.remove(%d)" % (v, r.randrange(n)))
                    n -= 1
                elif what == 3 and n:
                    self.put("%s[%d] = %s" % (v, r.randrange(n), self.shape(1)))
                elif what == 4:
                    self.put("%s.insert(%d, %s)" % (v, r.randrange(n + 1), self.shape(1)))
                    n += 1
                elif what == 5:
                    self.put("%s.clear()" % v)
                    n = 0
                elif what == 6: self.put("val %s = %s.copy()" % (self.new(), v))
                elif what == 7: self.put("c.add(%s.filter(func(s: Sh) -> Bool { return s.id() > 3 }).len())" % v)
                elif r.random() < 0.3: self.put("%s.reverse()" % v)
            if r.random() < 0.5: self.put("for %sx in %s { c.add(%sx.id()) }" % (v, v, v))

    # ── Statements ──

    def block(self, n):
        self.tab += 1
        self.scopes.append({k: [] for k in KINDS})
        kept = dict(self.len)
        for _ in range(n): self.statement()
        self.scopes.pop()
        for x in kept: kept[x] = min(kept[x], self.len.get(x, 0))   # (it may not run)
        self.len = kept
        self.tab -= 1

    def statement(self):
        r = self.r
        v = self.new()
        if self.later and r.random() < 0.3: return self.later_statement(v)
        k = r.randrange(50 if self.wide else 41)
        deep = self.tab > 3
        if k < 4:
            self.put("c.add(%s)" % self.num(3))
        elif k < 6:
            self.put("val %s = %s" % (v, self.num(3)))
            self.have("int", v)
        elif k < 9:
            self.put("val %s = %s" % (v, self.dval(2)))
            self.have("d", v)
        elif k < 11:
            self.put("var %s = %s" % (v, self.dval(2)))
            self.have("vard", v)
        elif k == 11 or k == 12:
            x = self.any("vard")
            self.put("%s = %s" % (x, self.dval(2)) if x else "%s.n()" % self.made(2))
        elif k == 13:
            self.put("val %s = U(c, %s)" % (v, self.num(2)))
            self.put("c.add(seeu(%s))" % v)
        elif k < 16:
            n = r.randrange(1, 4)
            self.put("var %s = [%s]" % (v, ", ".join(self.dval(1) for _ in range(n))))
            self.have("ds", v)
            self.len[v] = n
        elif k < 20:
            x = self.any("ds")
            if not x or x in self.fixed: return self.put("c.add(%d)" % k)
            n = self.len.get(x, 0)
            if self.loops: n = min(n, 1)
            what = r.randrange(7)
            at = r.randrange(min(n, 2)) if n else 0      # (two stay, whatever an expression pops)
            if what == 0 and not self.loops:
                self.put("%s.push(%s)" % (x, self.dval(2)))
                self.len[x] += 1
            elif what == 1 and n > 1:
                self.put("%s.pop()" % x)
                self.len[x] -= 1
            elif what == 2 and n > 1:
                self.put("val %s = %s.remove(%d)" % (v, x, at))
                self.len[x] -= 1
                self.have("d", v)
            elif what == 3 and n: self.put("%s[%d] = %s" % (x, at, self.dval(2)))
            elif what == 4: self.put("%s.reverse()" % x)
            elif what == 5 and not self.loops:
                self.put("%s.clear()" % x)
                self.len[x] = 0
            elif what == 6 and n and not self.loops:
                self.put("%s.insert(%d, %s)" % (x, at, self.dval(2)))
                self.len[x] += 1
            else: self.put("c.add(%s.len())" % x)
        elif k < 23:
            var = r.random() < 0.5
            self.put("%s %s = %s" % ("var" if var else "val", v, self.handle(2)))
            self.have("varsh" if var else "sh", v)
        elif k == 23:
            x = self.any("varsh")
            if x: self.put("%s = %s" % (x, self.handle(2)))
        elif k == 24:
            self.put("var %s: [shared D] = [%s, %s]" % (v, self.handle(1), self.handle(1)))
            self.have("hs", v)
            self.len[v] = 2
        elif k == 25:
            x = self.any("hs")
            if not x or x in self.fixed: return
            if r.random() < 0.5 and self.len.get(x, 0): self.put("%s[0] = %s" % (x, self.handle(2)))
            elif not self.loops:
                self.put("%s.clear()" % x)
                self.len[x] = 0
        elif k == 26:
            self.put("var %s: D? = %s" % (v, r.choice(("null", self.made(1)))))
            self.put("if %s != null { c.add(1) }" % v)
            if r.random() < 0.5: self.put("%s = %s" % (v, r.choice(("null", self.made(1)))))
        elif k == 27:
            a, b = self.new(), self.new()
            t = "(%s, %s)" % (self.dval(1), r.choice((self.num(1), "7")))
            if r.random() < 0.5:
                self.put("val %s = %s" % (v, t))
                t = v
            self.put("val (%s, %s) = %s" % (a, b, t))
            self.have("d", a)
            self.have("int", b)
        elif k == 28 and not deep:
            a = self.new()
            e = r.choice(("En.Has(%s)" % self.dval(1), "En.Two(%s, %s)" % (self.dval(1), self.dval(1)), "En.No"))
            if r.random() < 0.5:
                self.put("val %s = %s" % (v, e))
                e = v
            self.put("match %s {" % e)
            self.put("    En.Has(%s) -> { c.add(%s.k) }" % (a, a))
            self.put("    En.Two(%s, %sb) -> { c.add(%s.k * %sb.k) }" % (a, a, a, a))
            self.put("    else -> { c.add(3) }")
            self.put("}")
        elif k == 29:
            x = self.any("d") if r.random() < 0.7 else self.any("sh")
            if not x: return
            self.put("val %s = func() -> Int { return %s.k }" % (v, x))
            self.have("f", v)
        elif k == 30:
            self.put("var %s: Map[Int, D] = Map()" % v)
            self.put("%s.put(1, %s)" % (v, self.dval(1)))
            if r.random() < 0.5: self.put("%s.put(1, %s)" % (v, self.dval(1)))
            self.have("m", v)
        elif k == 31:
            self.put("val %s = H(%s, %s)" % (v, self.dval(1), self.dval(1)))
            self.have("h", v)
        elif k == 32:
            e = self.r.choice((self.made(0), "[%s]" % self.made(0), "shared %s" % self.made(0)))
            self.put('val %s = spawn("t") { return %s }' % (v, e))
            self.put("val %sr = await %s" % (v, v))
        elif k == 33 and not self.loops:
            self.put("defer c.add(%d)" % r.randrange(90))
        elif k < 37 and not deep:
            self.put("if %s %% 2 == %d {" % (self.num(2), r.randrange(2)))
            self.block(r.randrange(1, 4))
            if r.random() < 0.4:
                self.put("} else {")
                self.block(r.randrange(1, 3))
            self.put("}")
        elif k == 37 and not deep:
            self.put("for %s in range(%s) {" % (v, r.choice(("2", "idn(D(c, 2).k)", "D(c, 1).k + 1"))))
            self.loop(None, r.randrange(1, 4))
        elif k < 40 and not deep:
            x = self.any("ds")
            what = r.choice((x, "mkl(c, %s)" % self.num(1), "[%s, %s]" % (self.made(1), self.made(1)))) if x else "mkl(c, %s)" % self.num(1)
            self.put("for %s in %s {" % (v, what))
            self.put("    c.add(%s.k)" % v)
            self.loop(x if what == x else None, r.randrange(0, 3))
        elif k == 41:
            self.put("var %s = [1, 2]" % v)
            self.put("%s[idn(%s %% 2 + 2) %% 2] %s %s" % (v, r.choice((self.num(1), "%s.k" % self.dval(0))), r.choice(("+=", "-=", "=")), self.num(2)))
            self.put("c.add(%s[0] %% 1000)" % v)
        elif k == 42:
            self.put("val %s: [Sh] = [%s]" % (v, ", ".join("S1(c, %s)" % self.num(1) for _ in range(r.randrange(1, 3)))))
            if r.random() < 0.5: self.put("c.add(%s[0].id())" % v)
            elif r.random() < 0.5: self.put("match %s[0] { S1(y) -> { c.add(y.k) }\n        else -> {} }" % v)
        elif k == 43:
            x = self.any("m")
            if x: self.put("if %s.%s %s null { c.add(5) }" % (x, r.choice(("get(1)", "find(1)", "find(2)")), r.choice(("==", "!="))))
        elif k == 44:
            self.put("val %s = (%s, %s)" % (v, self.dval(1), self.dval(1)))
            self.put("val (%s, %s) = %s" % (r.choice((("_", v + "b"), (v + "b", "_"))) + (v,)))
            self.put("c.add(%sb.k)" % v)
        elif k == 45:
            self.put("var %s: Sh = S1(c, %s)" % (v, self.num(1)))
            if r.random() < 0.5: self.put("%s = S1(c, %s)" % (v, self.num(1)))
            self.put("c.add(poly(%s))" % v)
        elif k == 46:
            self.put("var %s = N(c, %s)" % (v, self.num(1)))
            self.put("val %ss = %s.s + %s" % (v, v, self.string(1)))
            self.put("c.add(%ss.len())" % v)
        elif k == 48:
            self.put('val %s = spawn("t") { return %s }' % (v, self.num(2)))
            self.put("c.add(await %s)" % v)
        elif k == 49:
            self.put("c.add(call(func() -> Int { return %s }))" % self.num(1))
        elif k == 47:
            self.put("match good(c, %s) {" % self.num(2))
            self.put("    Result.Ok(n) -> { c.add(n % 1000) }")
            self.put("    Result.Err(n) -> { c.add(n % 1000 + 1) }")
            self.put("}")
        elif self.tab and not self.loops:
            self.put("if %s %% 5 == 0 { return }" % self.num(1))

    def loop(self, over, n):
        self.loops += 1
        if over: self.fixed.append(over)
        self.block(n)
        if self.r.random() < 0.3:
            self.put("    if %s %% 3 == 0 { %s }" % (self.num(1), self.r.choice(("break", "continue"))))
        if over: self.fixed.remove(over)
        self.loops -= 1
        self.put("}")


def write(seed, k):
    g = Gen(random.Random(seed * 1000 + k), k % 3 == 0, k >= FUNCTIONS)
    for _ in range(g.r.randrange(1, 5) if g.wide else g.r.randrange(3, 9)): g.statement()
    return "|".join(g.lines) or "c.add(1)"


def judge(args):
    ironc, workdir, seed = args
    shapes = [write(seed, k) for k in range(FUNCTIONS + LATER)]
    name = "s%d" % seed
    got, why = ends.numbers(ironc, workdir, shapes, name, ends.HEAD + MORE)
    if got is None: return seed, ["does not run: " + why[:1500]], 0
    own, why = ends.refused(ironc, workdir, shapes, got, False, name, ends.HEAD + MORE)
    race, why2 = ends.refused(ironc, workdir, shapes, got, True, name, ends.HEAD + MORE)
    if own is None or race is None: return seed, [(why or why2)[:1500]], 0
    for x in ("", ".iron", "_own.iron", "_race.iron"):
        if os.path.exists(os.path.join(workdir, name + x)) and not own: os.unlink(os.path.join(workdir, name + x))
    return seed, ["a correct program is refused:\n" + shapes[k].replace("|", "\n") for k in sorted(own)], len(race)


def main():
    ironc, workdir, first, count = os.path.abspath(sys.argv[1]), sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    jobs = int(sys.argv[5][2:]) if len(sys.argv) > 5 else 1
    os.makedirs(workdir, exist_ok=True)
    bad = followed = 0
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        for seed, why, n in pool.map(judge, [(ironc, workdir, s) for s in range(first, first + count)]):
            followed += n
            bad += len(why)
            for w in why: print("seed %d: %s" % (seed, w))
    print("turn_end_fuzz %s: %d functions, %d followed to the end, %d wrong" % ("FAILED" if bad else "OK", count * (FUNCTIONS + LATER), followed, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
