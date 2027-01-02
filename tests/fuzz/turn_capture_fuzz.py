#!/usr/bin/env python3
"""Random functions that make closures, hand them on and let go of them (#4362).

What a closure captured ends with the last one that has it. Each function
writes what happens, in order, into one number, as the shapes of
tests/integration/turn_capture_matrix.py do, and is judged as they are: the
number comes from a run, and a build without the checker that refuses the
correct program has another one. What the pass does not follow is counted only.

Usage: turn_capture_fuzz.py IRONC WORKDIR FIRST COUNT [-jN]
"""
import concurrent.futures
import os
import random
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "integration"))
import turn_capture_matrix as captures  # noqa: E402
import turn_end_matrix as ends  # noqa: E402

FUNCTIONS = 60
HEAD = captures.HEAD + '''
object Fv { var f: func() -> Int
    var d: D
    init(f: func() -> Int, d: D) { self.f = f
        self.d = d } }
func pair(a: D, b: D) -> func() -> Int { return func() -> Int { return a.k + b.k } }
func swaps(c: shared Log, k: Int) -> func() -> Int { var a = D(c, k)
    val b = D(c, k + 1)
    return func() -> Int { a = D(c, a.k + 2)
        return a.k + b.k } }
func twice(f: func() -> Int) -> func() -> Int { return func() -> Int { return f() + f() } }
func inner(c: shared Log, k: Int) -> func() -> Int { val a = D(c, k)
    val g = func() -> func() -> Int { val b = D(c, k + 1)
        return func() -> Int { return a.k + b.k } }
    return g() }
'''
READ = {"D": "%s.k", "V": "%s.k", "G": "%s.k", "S": "%s.k", "H": "%s.e.k", "A": "%s[1].k", "F": "%s()", "O": "%s.f()", "X": "%s.f()", "I": "%s"}


class Maker:
    """One function. A name is (name, kind, is it a `var`, depth in lambdas)."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.n = 0
        self.marks = 700
        self.left = 26
        self.names = []

    def new(self):
        self.n += 1
        return "x%d" % self.n

    def mark(self):
        self.marks += 1
        return "c.add(%d)" % self.marks

    def pick(self, kinds, var=False):
        found = [x for x in self.names if x[1] in kinds and (x[2] or not var)]
        return self.r.choice(found) if found else None

    def value(self, kind):
        r, k = self.r, self.r.randrange(1, 90)
        old = self.pick(kind) if r.random() < 0.35 else None
        if old:
            return old[0]
        if kind == "D":
            return r.choice(["D(c, %d)", "mk(c, %d)", "D(c, %d)"]) % k
        if kind in "VG":
            return "%s(c, %d)" % (kind, k)
        if kind == "S":
            return r.choice(["shared D(c, %d)", "mksh(c, %d)"]) % k
        if kind == "H":
            return "H(%s, %s)" % (self.value("D"), self.value("D"))
        if kind == "A":
            return "[%s, %s]" % (self.value("D"), self.value("D"))
        if kind == "I":
            return str(k)
        if kind == "O":
            return "Fn(%s)" % self.value("F")
        if kind == "X":
            return "shared Fv(%s, %s)" % (self.value("F"), self.value("D"))
        return self.function(k)

    def function(self, k):
        r = self.r
        way = r.randrange(12)
        if way == 0:
            return "adder(%s)" % self.value("D")
        if way == 1:
            return "pair(%s, %s)" % (self.value("D"), self.value("D"))
        if way == 2:
            return "swaps(c, %d)" % k
        if way == 3:
            return "twice(%s)" % self.value("F")
        if way == 4:
            return "inner(c, %d)" % k
        if way == 5:
            return "same(%s)" % self.value("F")
        return self.closure()

    def closure(self):
        r = self.r
        # (one that captured the place it is put into would call itself)
        some = [x for x in self.names if x[1] not in "LX" and not (x[2] and x[1] in "FO")]
        some = r.sample(some, min(len(some), r.randrange(1, 5)))
        body = []
        for x in some:
            if x[2] and x[1] in "DSV" and r.random() < 0.35:
                body.append("%s = %s" % (x[0], self.fresh(x[1])))
        if r.random() < 0.3:
            body.append(self.mark())
        gives = " + ".join([READ[x[1]] % x[0] for x in some] + [str(r.randrange(9))])
        if r.random() < 0.2:
            n = self.new()
            body.append("val %s = func() -> Int { return %s }" % (n, gives))
            gives = "%s() + 1" % n
        return "func() -> Int { %s }" % "|".join(body + ["return " + gives])

    def fresh(self, kind):
        k = self.r.randrange(1, 90)
        return {"D": "D(c, %d)", "S": "shared D(c, %d)", "V": "V(c, %d)"}[kind] % k

    def statement(self, deep):
        r = self.r
        self.left -= 1
        way = r.randrange(26)
        if way < 8:
            kind = r.choice("DDSVGHAIFFFFOX")
            value = self.value(kind)
            name, var = self.new(), r.random() < 0.4
            typed = ": [D; 2]" if kind == "A" else ""
            self.names.append((name, kind, var, deep))
            return ["%s %s%s = %s" % ("var" if var else "val", name, typed, value)]
        if way < 11:
            to = self.pick("DSVFOXH", True)
            if to:
                value = self.value(to[1])
                if value != to[0]:
                    return ["%s = %s" % (to[0], value)]
        if way < 14:
            f = self.pick("FOX")
            if f:
                return ["c.add(%s)" % (READ[f[1]] % f[0])]
        if way == 14:
            name = self.new()
            fs = [self.value("F") for _ in range(r.randrange(1, 4))]
            self.names.append((name, "L", True, deep))
            return ["var %s: [func() -> Int] = [%s]" % (name, ", ".join(fs))]
        if way < 18:
            fs = self.pick("L")
            if fs:
                return [r.choice([
                    "%s.push(%s)" % (fs[0], self.value("F")), "%s.clear()" % fs[0],
                    "if %s.len() > 0 { c.add(%s[0]()) }" % (fs[0], fs[0]), "if %s.len() > 0 { %s[0] = %s }" % (fs[0], fs[0], self.value("F")),
                    "if %s.len() > 0 { %s.remove(0) }" % (fs[0], fs[0]),
                    "for g%d in %s { c.add(g%d()) }" % (self.left, fs[0], self.left)])]
        if way == 18:
            return ["c.add(run2(c, %s) + num(c, 3))" % self.value("F")]
        if way == 19:
            x = self.pick("X")
            if x:
                return [r.choice(["%s.f = %s" % (x[0], self.value("F")), "%s.d = %s" % (x[0], self.value("D"))])]
        if way == 20 and deep < 3:
            return ["defer c.add(%d)" % r.randrange(800, 900)]
        if way == 21:
            x, y = self.pick("DHAG"), self.pick("DHAG")
            if x and not x[2] and not y[2]:
                n = self.new()
                return ["val %s = spawn(\"t\") { return %s + %s }" % (n, READ[x[1]] % x[0], READ[y[1]] % y[0]), "c.add(await %s)" % n]
        if way < 25 and deep < 3 and self.left > 3:
            kept = len(self.names)
            inside = self.block(deep + 1, r.randrange(1, 6))
            del self.names[kept:]
            head = r.choice(["if num(c, 1) > 0 {", "if c.n % 2 == 0 {", "{"])
            if r.random() < 0.15:
                inside.append("if c.n % 3 == 0 { return }")
            tail = ["} else { c.add(6) }"] if head[0] == "i" and r.random() < 0.3 else ["}"]
            return [head] + inside + tail
        return [self.mark()]

    def block(self, deep, count):
        out = []
        for _ in range(count):
            out += self.statement(deep)
        return out

    def text(self):
        out = ["val a0 = D(c, 91)", "var b0 = D(c, 92)", "val n0 = 5"]
        self.names = [("a0", "D", False, 0), ("b0", "D", True, 0), ("n0", "I", False, 0)]
        while self.left > 0:
            out += self.statement(0)
        return "|".join(out + [self.mark()])


def judge(ironc, workdir, seed):
    shapes = [Maker(seed * 1000 + k).text() for k in range(FUNCTIONS)]
    name = "capture_fuzz%d" % seed
    got, why = ends.numbers(ironc, workdir, shapes, name, HEAD)
    if got is None:
        return ["seed %d: the functions do not run: %s" % (seed, why[:1500])], 0, 0
    own, why = ends.refused(ironc, workdir, shapes, got, False, name, HEAD)
    race, why2 = ends.refused(ironc, workdir, shapes, got, True, name, HEAD)
    for end in ("", ".iron", "_own.iron", "_race.iron"):
        if own is not None and race is not None and not own:
            os.remove(os.path.join(workdir, name + end))
    if own is None or race is None:
        return ["seed %d: %s" % (seed, why or why2)], 0, 0
    return ["seed %d, %d, a correct program is refused: %s" % (seed, k, shapes[k]) for k in sorted(own)], len(race), len(shapes)


def main():
    ironc, workdir, first, count = os.path.abspath(sys.argv[1]), sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    jobs = int(sys.argv[5][2:]) if len(sys.argv) > 5 else 1
    os.makedirs(workdir, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(lambda s: judge(ironc, workdir, s), range(first, first + count)))
    bad = [b for r in results for b in r[0]]
    for b in bad:
        print(b)
    print("turn_capture_fuzz %s: %d of %d functions followed, %d wrong"
          % ("FAILED" if bad else "OK", sum(r[1] for r in results), sum(r[2] for r in results), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
