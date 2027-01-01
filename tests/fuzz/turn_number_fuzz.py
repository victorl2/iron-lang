#!/usr/bin/env python3
"""Loops that only calculate with numbers, against the program that is run
(#3901).

A build without the checker runs such a loop of a turn, or of `main`, from a
short list of operations (borrow_turn_numbers.c). Here random ones are run by
the compiled program, and turn_end_matrix.py writes the number that each comes
to into a correct program, which must be accepted, and into a racing one. A
number that the pass has wrong refuses the first.

A second stream has loops of `main` that call functions which write a global,
also from within a string, an index and an argument. What the global comes to
decides which element the turns write.

A third stream has objects and lists of numbers beside the variables (#3937):
fields, methods that change them, two handles to one object, objects that are
lent, and lists that are written, pushed to and gone over.

A fourth stream picks the object or the list by a number (#3996): lists of
objects, of handles and of lists, lists of a fixed length, handles and copies
that get a name, functions that return a handle, methods of a list in a loop
and of a long list outside one. Half of its programs have all of that in
globals which `main` changes, where a function is also lent what it changes.

A fifth stream makes things in the loop (#4012): objects, lists, lists of a
fixed length and tuples, by their `init`, by functions and behind handles. It
changes maps and sets of numbers, reads lists through views and has `shared`
lists. Half of its programs have these in globals too.

Usage: turn_number_fuzz.py IRONC WORKDIR [--seed N] [--count N] [--jobs N]
"""
import argparse
import concurrent.futures
import os
import random
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "integration"))
import turn_end_matrix as ends  # noqa: E402

PER_PROGRAM = 25


class Function:
    """One function of a number, whose loops are longer than what is followed
    node by node. `helpers`: what it may call: (name, how many parameters)."""

    ticks = False   # calls functions that write the global T

    def __init__(self, rnd, name, params, helpers, long_loops):
        self.rnd, self.name, self.params, self.helpers = rnd, name, params, helpers
        self.vars, self.fixed, self.flags = [], ["p%d" % k for k in range(params)], []
        self.count, self.long = 0, long_loops
        self.lines = []

    def fresh(self, kind):
        self.count += 1
        return "%s%d" % (kind, self.count)

    def number(self, depth=0):
        r = self.rnd
        k = r.randrange(12 if depth < 3 else 3)
        names = self.vars + self.fixed
        if k < 2 and names:
            return r.choice(names)
        if k < 3:
            return str(r.choice([0, 1, 2, 3, 5, 7, 10, 31, 64, 255, 1000, 65537, 9223372036854775807]) if r.random() < 0.9 else r.randrange(1 << 40))
        a, b = self.number(depth + 1), self.number(depth + 1)
        if k < 7:
            return "(%s %s %s)" % (a, r.choice(["+", "-", "*", "+", "-", "&", "|", "^"]), b)
        if k == 7:
            return "(%s %s %d)" % (a, r.choice(["%", "/"]), r.choice([1, 2, 3, 7, 10, 97, 1000]))
        if k == 8:
            return "%s(%s, %s)" % (r.choice(["min", "max"]), a, b)
        if k == 9:
            return r.choice(["(-%s)", "(~%s)"]) % a
        if k == 10 and self.helpers:
            name, params = r.choice(self.helpers)
            return "%s(%s)" % (name, ", ".join(self.number(depth + 1) for _ in range(params)))
        if k == 11:
            return r.choice(["Int(Int32(%s %% 1000))", "Int(UInt8(%s & 127))", "((%s & 1023) << 3)", "((%s & 65535) >> 2)"]) % a
        return a

    def truth(self, depth=0):
        r = self.rnd
        k = r.randrange(8 if depth < 2 else 5)
        if k == 0 and self.flags:
            return r.choice(self.flags)
        if k < 5:
            return "%s %s %s" % (self.number(2), r.choice(["==", "!=", "<", "<=", ">", ">="]), self.number(2))
        if k == 5:
            return "not (%s)" % self.truth(depth + 1)
        return "(%s) %s (%s)" % (self.truth(depth + 1), r.choice(["and", "or"]), self.truth(depth + 1))

    def put(self, depth, text):
        self.lines.append("    " * (depth + 1) + text)

    def block(self, depth, loops, size):
        scope = len(self.vars), len(self.fixed), len(self.flags)
        for _ in range(size):
            self.statement(depth, loops)
        self.vars, self.fixed, self.flags = self.vars[:scope[0]], self.fixed[:scope[1]], self.flags[:scope[2]]

    def statement(self, depth, loops):
        r = self.rnd
        if self.ticks and r.random() < 0.4:
            tick = "tick%d(%s)" % (r.randrange(2), self.number(2))
            name = self.fresh("w")
            return self.put(depth, r.choice([
                tick, "val %s = %s" % (name, tick), 'val %s = "{%s}"' % (name, tick), "val %s = GA[%s %% 3]" % (name, tick),
                "val %s = GG[%s %% 2].len()" % (name, tick), 'print("{%s}")' % tick, 'val %s = "a" + "{%s}"' % (name, tick),
                "val %s = GG[%s %% 2][%s %% 2]" % (name, tick, tick), "T += %s" % tick, "T = T ^ %s" % tick,
                "if %s %% 3 == 0 { T += 1 }" % tick, "val %s = min(%s, T)" % (name, tick)]))
        k = r.randrange(14)
        if k < 2:
            name = self.fresh("v")
            self.put(depth, "var %s = %s" % (name, self.number()))
            self.vars.append(name)
        elif k == 2:
            name = self.fresh("w")
            self.put(depth, "val %s = %s" % (name, self.number()))
            self.fixed.append(name)
        elif k == 3:
            name = self.fresh("b")
            self.put(depth, "var %s = %s" % (name, self.truth()))
            self.flags.append(name)
        elif k == 4 and self.flags:
            self.put(depth, "%s = %s" % (r.choice(self.flags), self.truth()))
        elif k < 9 and self.vars:
            self.put(depth, "%s %s %s" % (r.choice(self.vars), r.choice(["=", "=", "+=", "-=", "*=", "^="]), self.number()))
        elif k < 11 and depth < 4:
            self.put(depth, "if %s {" % self.truth())
            self.block(depth + 1, loops, r.randrange(1, 3))
            if r.random() < 0.3:
                self.put(depth, "} elif %s {" % self.truth())
                self.block(depth + 1, loops, r.randrange(1, 3))
            if r.random() < 0.5:
                self.put(depth, "} else {")
                self.block(depth + 1, loops, r.randrange(1, 3))
            self.put(depth, "}")
        elif k == 11 and loops and depth > 1:
            self.put(depth, "if %s { %s }" % (self.truth(), r.choice(["break", "continue"])))
        elif k == 12 and loops < 2 and depth < 4:
            self.loop(depth, loops, r.randrange(1, 5))
        elif self.helpers and r.random() < 0.3:
            name, params = r.choice(self.helpers)
            self.put(depth, "%s(%s)" % (name, ", ".join(self.number(2) for _ in range(params))))

    def loop(self, depth, loops, rounds):
        r = self.rnd
        name = self.fresh("k")
        if r.random() < 0.65:
            self.put(depth, "for %s in range(%d) {" % (name, rounds))
            self.fixed.append(name)
            self.block(depth + 1, loops + 1, r.randrange(1, 5))
            self.fixed.remove(name)
        else:
            self.put(depth, "var %s = 0" % name)
            self.put(depth, "while %s < %d {" % (name, rounds))
            self.put(depth + 1, "%s += 1" % name)
            self.fixed.append(name)
            self.block(depth + 1, loops + 1, r.randrange(1, 5))
            self.fixed.remove(name)
        self.put(depth, "}")

    def text(self):
        for _ in range(2):
            name = self.fresh("v")
            self.put(0, "var %s = %s" % (name, self.number(2)))
            self.vars.append(name)
        for _ in range(self.rnd.randrange(1, 3)):
            if self.long:
                self.loop(0, 0, self.rnd.choice([70, 130, 400, 1500]))
            else:
                self.statement(0, 0)
        self.put(0, "return %s" % " ^ ".join(self.vars))
        return "func %s(%s) -> Int {\n%s\n}\n" % (self.name, ", ".join("p%d: Int" % k for k in range(self.params)), "\n".join(self.lines))


BOXES = """object Tray { var a: Int
    var b: Int
    var on: Bool
    init(a: Int) { self.a = a
        self.b = 1
        self.on = false }
    func add(k: Int) { self.a = (self.a * 3 + k) % 100003 }
    func bump(k: Int) -> Int { self.b += k & 7
        if self.on { self.add(self.b) }
        return self.b }
    readonly func sum() -> Int { return self.a + self.b } }
object Pair { var x: Tray
    val h: shared Tray
    init(h: shared Tray) { self.x = Tray(5)
        self.h = h }
    func go(k: Int) { self.x.add(k)
        self.h.add(self.x.a)
        self.h.on = not self.h.on } }
func lent(b: Tray, k: Int) -> Int { return b.sum() ^ k }
func held(b: shared Tray, k: Int) -> Int { b.a ^= k & 255
    return b.bump(k) }
func into(var b: Tray, var n: Int, k: Int) { b.b += k & 3
    n = (n + b.sum()) % 1009 }
func most(xs: [Int], k: Int) -> Int { return max(xs[(k & 1023) % xs.len()], k) }
"""


class Boxes(Function):
    """A function whose loops change objects and lists."""

    boxes, lists = ["o1", "o2", "h1", "h2", "p.x", "p.h"], ["l1", "l2"]

    def number(self, depth=0):
        r = self.rnd
        if r.random() < 0.3:
            box, xs = r.choice(self.boxes), r.choice(self.lists)
            return r.choice(["%s.a" % box, "%s.b" % box, "%s.sum()" % box, "lent(%s, %d)" % (r.choice(["o1", "o2", "p.x"]), r.randrange(9)), "%s.len()" % xs,
                             "%s[(%s & 1023) %% %s.len()]" % (xs, Function.number(self, 2), xs), "most(%s, %d)" % (xs, r.randrange(99))])
        return Function.number(self, depth)

    def statement(self, depth, loops):
        r = self.rnd
        if r.random() > 0.5:
            return Function.statement(self, depth, loops)
        box, xs, n = r.choice(self.boxes), r.choice(self.lists), self.number(2)
        name = self.fresh("w")
        self.put(depth, r.choice([
            "%s.%s %s %s" % (box, r.choice("ab"), r.choice(["=", "+=", "^=", "-="]), n), "%s.add(%s)" % (box, n), "%s.bump(%s)" % (box, n),
            "%s.on = %s" % (box, self.truth()), "if %s.on { %s.add(1) }" % (box, r.choice(self.boxes)), "p.go(%s)" % n,
            "val %s = %s.bump(%s)" % (name, box, n), "val %s = held(%s, %s)" % (name, r.choice(["h1", "h2", "p.h"]), n),
            "into(%s, v1, %s)" % (r.choice(["o1", "o2", "p.x"]), n), "into(o1, o2.a, %s)" % n,
            "%s[(%s & 1023) %% %s.len()] %s %s" % (xs, self.number(2), xs, r.choice(["=", "+=", "^="]), n),
            "l2.push(%s)" % n, "for x%d in %s { %s.b ^= x%d }" % (self.count, xs, box, self.count)]))

    def text(self):
        for line in ("var o1 = Tray(3)", "var o2 = Tray(4)", "val h1 = shared Tray(5)", "val h2 = %s" % self.rnd.choice(["h1", "shared Tray(6)"]),
                     "var p = Pair(%s)" % self.rnd.choice(["h1", "h2", "shared Tray(7)"]), "var l1 = [1, 2, 3, 4, 5]", "var l2: [Int] = [7]"):
            self.put(0, line)
        out = Function.text(self)
        end = "".join(" ^ %s.a ^ (%s.b * 3)" % (b, b) for b in self.boxes) + " ^ l1[0] ^ l1[1] ^ l1[4] ^ l2[l2.len() - 1] ^ l2.len()"
        at = out.rindex("\n}")
        return out[:at] + end + out[at:]


def boxes(seed):
    """The same for the third stream."""
    rnd = random.Random("boxes%d" % seed)
    head, shapes = [BOXES], []
    for k in range(PER_PROGRAM):
        head.append(Boxes(rnd, "sum%d" % k, 0, [], True).text())
        shapes.append("c.add(sum%d() %% 1000)" % k)
    return "".join(head), shapes


def program(seed):
    """The declarations, and the shapes for turn_end_matrix.py."""
    rnd = random.Random(seed)
    head, shapes, helpers = [], [], []
    for k in range(4):
        params = rnd.randrange(3)
        head.append(Function(rnd, "help%d" % k, params, list(helpers), False).text())
        helpers.append(("help%d" % k, params))
    for k in range(PER_PROGRAM):
        head.append(Function(rnd, "sum%d" % k, 0, helpers, True).text())
        shapes.append("c.add(sum%d() %% 1000)" % k)
    return "".join(head), shapes


ROWS = BOXES + """func lift(var b: Tray, var n: Int, k: Int) { b.add(k)
    n = (n ^ b.sum()) & 65535 }
func three(f: [Int; 3], k: Int) -> Int { return f[k & 1] - f[2] }
func deep(p: Pair, k: Int) -> Int { return p.x.sum() * 3 + p.h.b + k }
func odd(x: Int) -> Bool { return x % 2 == 1 }
"""
ROW_NAMES = [("ts", "[Tray]", "[Tray(3), Tray(4), Tray(5)]"), ("hs", "[shared Tray]", "[shared Tray(6), shared Tray(7)]"), ("ps", "[Pair]", "[Pair(shared Tray(8)), Pair(shared Tray(9))]"),
             ("gs", "[[Int]]", "[[1, 2, 3], [4, 5]]"), ("f3", "[Int; 3]", "[1, 2, 3]"), ("f2", "[[Int; 2]; 2]", "[[1, 2], [3, 4]]"), ("tf", "[Tray; 2]", "[Tray(1), Tray(2)]"),
             ("l1", "[Int]", "[1, 2, 3, 4, 5]"), ("l2", "[Int]", "[7]"), ("ll", "[Int]", "[]")]
# Each is lent what it changes, and reads it as it was at the call.
LENDS = """func lent1(b: Tray, k: Int) -> Int { ts[k & 1].add(k)
    return b.sum() }
func lent2(f: [Int; 3], k: Int) -> Int { f3[k & 1] += k
    return f[0] ^ f[1] }
func lent3(p: Pair, k: Int) -> Int { ps[k & 1].x.add(k)
    hs[0].b += 1
    ps[0].h.b ^= k & 63
    return p.x.a + p.h.b }
func lent4(b: Tray, k: Int) -> Int { val z = lent1(b, k)
    return z ^ lent1(ts[1], z & 255) ^ b.a }
func pick(k: Int) -> shared Tray { if k % 4 == 2 { return hs[1] }
    return hs[k & 1] }
"""


class Rows(Boxes):
    """A function whose loops change what a number picks."""

    in_main = False

    def at(self, name, size):
        return "%s[%s & %d]" % (name, self.index(), size - 1)

    def index(self):
        r = self.rnd
        return "(%s %s %d)" % (r.choice(self.vars + self.fixed or ["3"]), r.choice(["+", "*", ">>", "^"]), r.randrange(1, 6))

    def box(self):
        r = self.rnd
        return r.choice([self.at("ts", 2), self.at("hs", 2), self.at("ps", 2) + ".x", self.at("ps", 2) + ".h", self.at("tf", 2), "ts[2]", "hs[0]"]
                        + (["pick(%s & 3)" % self.index()] if self.in_main else []))

    def cell(self):
        r = self.rnd
        return r.choice([self.box() + ".a", self.box() + ".b", self.at("gs[%d]" % r.randrange(2), 2), self.at("gs", 2) + "[1]", self.at("f3", 2), "f3[2]",
                         self.at("f2", 2) + "[%s & 1]" % self.index(), self.at("l1", 4), "l2[0]"])

    def number(self, depth=0):
        r = self.rnd
        if r.random() < 0.35 and depth < 3:
            return r.choice([self.cell(), self.cell(), self.box() + ".sum()", "three(f3, %d)" % r.randrange(9), "deep(%s, %d)" % (self.at("ps", 2), r.randrange(9)),
                             self.at("gs", 2) + ".len()", "l1.sum()", "l2.len()", "most(%s, %d)" % (self.at("gs", 2), r.randrange(99))])
        return Function.number(self, depth)

    def statement(self, depth, loops):
        r = self.rnd
        if r.random() > 0.55:
            return Function.statement(self, depth, loops)
        n, name = self.number(2), self.fresh("w")
        lends = ["val %s = lent1(%s, %s & 255)" % (name, self.at("ts", 2), n), "val %s = lent2(f3, %s & 255)" % (name, n), "val %s = lent3(%s, %s & 255)" % (name, self.at("ps", 2), n),
                 "val %s = lent4(ts[0], %s & 255)" % (name, n)]
        kind = r.randrange(5)
        if kind == 0 and self.in_main:
            self.put(depth, r.choice(lends))
            self.fixed.append(name)
        elif kind == 1:
            of = r.choice([self.at("ts", 2), self.at("hs", 2), self.at("ps", 2) + ".h", self.at("tf", 2)])
            self.put(depth, "%s %s = %s" % ("val" if r.random() < 0.6 or of[0] in "hp" else "var", name, of))
            mine = self.lines[-1].strip().startswith("var") or of[0] in "hp"
            if mine:
                self.put(depth, "%s.add(%s)" % (name, n))
            self.put(depth, "%s += 1" % self.cell())
            self.put(depth, "%s ^= %s.a" % (r.choice(["v1", "l1[0]", "ts[0].b"]), name))
        elif kind == 2 and loops < 3:
            over = r.choice(["ts", "hs", "ps", "tf"])
            self.put(depth, "for %s in %s {" % (name, over))
            part = {"ps": name + ".x"}.get(over, name)
            self.put(depth + 1, r.choice(["v1 = v1 * 3 + %s.sum()" % part, "ts[1].b ^= %s.a" % part if over != "tf" else "v1 += %s.b" % part, "hs[0].a += %s.b" % part if over != "tf" else "v1 ^= %s.a" % part]))
            if over == "hs":
                self.put(depth + 1, "%s.add(v1 & 255)" % name)
            self.put(depth, "}")
        else:
            row = r.choice([self.at("gs", 2), "l1", "l2"])
            self.put(depth, r.choice([
                "%s %s %s" % (self.cell(), r.choice(["=", "+=", "^=", "-="]), n), "%s.add(%s)" % (self.box(), n), "%s.bump(%s)" % (self.box(), n),
                "%s.on = %s" % (self.box(), self.truth()), "%s.go(%s & 255)" % (self.at("ps", 2), n), "lift(%s, %s, %s)" % (self.at("ts", 2), self.at("l1", 4), n),
                "lift(%s, v1, %s)" % (self.at("tf", 2), n), "%s.push(%s)" % (row, n), "if %s.len() > 5 { v1 ^= %s.pop() }" % (row, row) if row[0] == "l" else "gs[0].push(%s)" % n,
                "if %s.len() > 5 { v1 += %s.remove(%d) }" % (row, row, r.randrange(5)) if row[0] == "l" else "gs[1].reverse()",
                "%s.insert(%d, %s)" % (row, r.randrange(2), n) if row[0] == "l" else "gs[0].sort()", "%s.%s()" % (r.choice(["l1", "l2", "gs[1]"]), r.choice(["sort", "reverse"])),
                "if l2.contains(%s) { v1 += 3 }" % n, "if l2.len() > 40 {\n%sl2.clear()\n%sl2.push(3) }" % ("    " * (depth + 2), "    " * (depth + 2))]))

    def after(self):
        """Methods of a long list, outside a loop."""
        r = self.rnd
        self.put(0, "for kk in range(%d) { ll.push((kk * %d) %% 1009) }" % (r.choice([70, 300, 900]), r.choice([1, 7, 331])))
        for k in range(r.randrange(1, 5)):
            self.put(0, r.choice(["ll.sort()", "ll.reverse()", "ll.insert(%d, v1)" % r.randrange(60), "v1 ^= ll.remove(%d)" % r.randrange(60), "v1 ^= ll.pop()", "v1 += ll.sum()",
                                  "if ll.contains(%d) { v1 += 5 }" % r.randrange(1009), "val y%d = ll[%d..%d]\n    v1 = v1 * 3 + y%d[7] + y%d.len()" % (k, r.randrange(9), r.randrange(40, 70), k, k),
                                  "val y%d = ll.map(func(x: Int) -> Int { return x * %d + 1 })\n    v1 ^= y%d[9]" % (k, r.randrange(9), k),
                                  "val y%d = ll.filter(odd)\n    v1 ^= y%d[9] + y%d.len()" % (k, k, k), "ll[%d] = v1" % r.randrange(60),
                                  "v1 ^= ll.reduce(v1, func(a: Int, x: Int) -> Int { return a * 3 + x })"]))

    def text(self):
        if not self.in_main:
            for name, kind, init in ROW_NAMES:
                self.put(0, "var %s: %s = %s" % (name, kind, init))
        first = len(self.lines)
        out = Function.text(self)
        end = "".join(" ^ %s" % x for x in ("ts[0].a", "ts[1].b", "ts[2].a", "hs[0].a", "hs[1].b", "ps[0].x.a", "ps[1].h.b", "gs[0][1]", "gs[1][0]", "f3[0]", "f3[1] * 3", "f2[1][0]",
                                            "tf[1].a", "l1[1]", "l1.len()", "l2.len()", "l1.sum()"))
        lines = len(self.lines)
        self.after()
        more = "\n".join(self.lines[lines:])
        at = out.rindex("    return ")
        assert first < lines
        return out[:at] + more + "\n" + out[at:out.rindex("\n}")] + end + out[out.rindex("\n}"):]


def rows(seed):
    """The fourth stream, in locals of the turns."""
    rnd = random.Random("rows%d" % seed)
    head, shapes = [ROWS], []
    for k in range(10):
        head.append(Rows(rnd, "sum%d" % k, 0, [], True).text())
        shapes.append("c.add(sum%d() %% 1000)" % k)
    return "".join(head), shapes


MADE = BOXES + """object Pos { val x: Int
    val y: Int }
object Pack { var a: Tray
    val h: shared Tray
    var ys: [Int]
    var n: Int
    init(h: shared Tray, k: Int) { self.a = Tray(k & 255)
        self.h = h
        self.ys = [k & 15, 1]
        self.n = 0
        self.a.add(k & 7)
        self.n = self.a.a + 1 }
    func go(k: Int) -> Int { self.n = (self.n * 3 + k) & 65535
        self.ys.push(self.n)
        self.h.add(self.n)
        self.a.b = self.h.b + 1
        return self.ys.len() + self.n } }
func tray1(k: Int) -> Tray { var a = Tray(k & 1023)
    if k % 3 == 0 { return Tray(7) }
    a.b = k & 31
    return a }
func tray2(k: Int) -> shared Tray { val a = shared Tray(k & 1023)
    a.add(k & 63)
    return a }
func nums(k: Int) -> [Int] { var xs: [Int] = []
    for j in range(k & 3) { xs.push(j * 5 + (k & 15)) }
    xs.push(k & 7)
    return xs }
func duo(k: Int) -> (Int, Tray) { return ((k & 255) + 1, tray1(k)) }
func ints(k: Int) -> (Int, Int) { val z = k & 1023
    return (z, z * 3) }
func sumv(v: View[Int]) -> Int { var s = 0
    for x in v { s = (s * 3 + x) & 1048575 }
    return s + v.len() }
func longer(var xs: [Int], k: Int) { xs[0] += k & 7
    if xs.len() < 9 { xs.push(k & 255) } }
func table(m: Map[Int, Int], k: Int) -> Int { return m.get_or(k & 7, 5) + m.len() }
func turned(b: Tray, k: Int) -> Tray { var c = b
    c.a = b.b + (k & 15)
    c.b = b.a
    return c }
"""
MADE_NAMES = [("o1", "Tray", "Tray(3)"), ("h1", "shared Tray", "shared Tray(4)"), ("l1", "[Int]", "[1, 2, 3, 4, 5]"), ("l2", "[Int]", "[7]"), ("m1", "Map[Int, Int]", "Map()"), ("m2", "Map[String, Int]", "Map()"),
              ("m3", "Map[Bool, Bool]", "Map()"), ("s1", "Set[Int]", "Set()"), ("sl", "shared [Int]", "shared [1, 2, 3, 4]"), ("sm", "shared Map[Int, Int]", "shared Map()")]


class Made(Boxes):
    """A function whose loops make things, and change maps."""

    in_main = False

    def small(self):
        return "(%s & %d)" % (self.number(2), self.rnd.choice([3, 7, 7, 15, 127]))

    def number(self, depth=0):
        r = self.rnd
        if r.random() < 0.3 and depth < 3:
            n = "(%s & 1023)" % Function.number(self, 2)
            m = r.choice(["m1", "sm"])
            return r.choice(["tray1(%s).a" % n, "tray1(%s).sum()" % n, "tray2(%s).b" % n, "nums(%s)[0]" % n, "nums(%s).len()" % n, "Pos(%s, 3).x" % n, "Tray(%s).sum()" % n, "Pack(h1, %s).n" % n,
                             "lent(tray1(%s), 3)" % n, "sumv(l1.view())", "sumv(nums(%s))" % n, "sumv(l1.view().slice(1, 3 + (%s & 1)))" % n, "%s.get_or(%s & 7, 3)" % (m, n), "%s.len()" % m, "s1.len()",
                             "table(m1, %s)" % n, 'm2.get_or("%s", 2)' % r.choice("abc"), "sl[%s & 3]" % n, "sl.len()", "turned(o1, %s).a" % n, "[%s, 4, 9][%s & 1]" % (n, n), "o1.a", "h1.b",
                             "l1[%s & 3]" % n, "l2.len()", "turned(tray1(%s), 1).b" % n])
        return Function.number(self, depth)

    def use(self, depth, name, kind):
        """What the loop made is changed and read."""
        r = self.rnd
        n = self.number(2)
        if kind == "tray":
            return self.put(depth, r.choice(["%s.add(%s)", "%s.b ^= %s & 63", "v1 ^= %s.bump(%s)", "%s.on = %s %% 2 == 0", "into(%s, v1, %s)", "v1 += lent(%s, %s & 7)", "v1 ^= turned(%s, %s).b"]) % (name, n))
        if kind == "pack":
            return self.put(depth, r.choice(["v1 ^= %s.go(%s)", "%s.a.add(%s)", "%s.h.add(%s)", "%s.ys[1] += %s & 15", "v1 += %s.ys[0] + %s", "h1.b ^= %s.h.b + (%s & 7)"]) % (name, n))
        if kind == "list":
            return self.put(depth, r.choice(["%s.push(%s)", "%s[0] ^= %s", "v1 += %s.sum() ^ %s", "%s.insert(0, %s)", "longer(%s, %s)", "v1 ^= sumv(%s.view()) + (%s & 1)", "v1 += %s[%s & 0]",
                                             "%s.sort()\n" + "    " * (depth + 1) + "v1 ^= %s & 3", "v1 += %s.copy().len() + (%s & 3)"]) % (name, n))
        if kind == "map":
            return self.put(depth, r.choice(["%s.put(%s & 7, 3)", "v1 += %s.get_or(%s & 7, 1)", "if %s.has(%s & 7) { v1 += 1 }", "if %s.remove(%s & 7) { v1 += 5 }", "v1 += table(%s, %s)"]) % (name, n))

    def statement(self, depth, loops):
        r = self.rnd
        if r.random() > 0.6:
            return Function.statement(self, depth, loops)
        n, name = self.number(2), self.fresh("w")
        small = "(%s & 1023)" % n
        kind = r.randrange(10)
        if kind < 5 and (loops or depth):
            made, of = r.choice([("var %s = tray1(%s)", "tray"), ("var %s = Tray(%s)", "tray"), ("val %s = tray2(%s)", "tray2"), ("val %s = shared Tray(%s)", "tray2"), ("var %s = Pack(h1, %s)", "pack"),
                                 ("val %s = shared Pack(tray2(3), %s)", "pack"), ("var %s = nums(%s)", "list"), ("var %s = [%s, 2, 3]", "list"), ("var %s = l1[(%s & 1)..4]", "list"), ("var %s = o1", "tray"),
                                 ("val %s = h1", "tray2"), ("var %s: Map[Int, Int] = Map()", "map"), ("var %s = [tray1(1), tray1(%s)]", "trays"), ("var %s: [Int; 3] = [%s, 1, 2]", "fixed"),
                                 ("val %s = [[%s, 1], [2, 3, 4]]", "rows"), ("val (%s, x%d) = ints(%%s)" % ("%s", self.count), "ints"), ("val (%s, x%d) = duo(%%s)" % ("%s", self.count), "part"),
                                 ("val %s = l1.view().slice(%s & 1, 5)", "view"), ("val %s = shared [%s, 5]", "slist"), ("var %s = m1.copy()", "map")])
            self.put(depth, made % ((name, small) if made.count("%s") == 2 else name))
            x = "x%d" % self.count
            for _ in range(r.randrange(1, 4)):
                k = self.number(2)
                if of in ("tray", "pack", "list", "map"):
                    self.use(depth, name, of)
                elif of == "tray2":
                    self.put(depth, r.choice(["%s.add(%s)", "h1.a ^= %s.b + (%s & 7)", "v1 ^= held(%s, %s)", "v1 += %s.sum() ^ %s"]) % (name, k))
                elif of == "trays":
                    self.put(depth, r.choice(["%s[%s & 1].add(3)", "%s[0].b += %s & 7", "for y%d in %%s { v1 ^= y%d.sum() + (%%s & 1) }" % (self.count, self.count), "v1 += %s[1].a ^ %s"]) % (name, k))
                elif of == "fixed":
                    self.put(depth, r.choice(["%s[%s & 1] += 3", "v1 ^= %s[2] + %s", "for y%d in %%s { v1 += y%d ^ (%%s & 3) }" % (self.count, self.count)]) % (name, k))
                elif of == "rows":
                    self.put(depth, r.choice(["v1 += %s[%s & 1][0]", "v1 ^= %s[1].len() + %s"]) % (name, k))
                elif of == "ints":
                    self.put(depth, "v1 ^= %s * 3 + %s" % (name, x))
                elif of == "part":
                    self.put(depth, "v1 ^= %s * 3 + %s.sum()" % (name, x))
                elif of == "view":
                    self.put(depth, r.choice(["v1 += %s[%s & 3]", "v1 ^= sumv(%s) + (%s & 1)", "for y%d in %%s { v1 = v1 * 3 + y%d + (%%s & 1) }" % (self.count, self.count), "v1 += %s.len() ^ (%s & 3)"]) % (name, k))
                else:
                    self.put(depth, r.choice(["%s[%s & 1] += 1", "%s.push(%s)", "v1 ^= %s[0] + %s"]) % (name, k))
            return None
        m = r.choice(["m1", "sm"])
        self.put(depth, r.choice([
            "%s.put(%s, %s)" % (m, self.small(), n), "%s.put(%s, %s)" % (m, self.small(), n), "if %s.has(%s) { v1 += %s.len() }" % (m, self.small(), m), "if %s.remove(%s) { v1 ^= 9 }" % (m, self.small()),
            "%s.put(3, %s.get_or(3, 0) + 1)" % (m, m), "%s.put(5, %s)\n%sv1 ^= %s.get(5)" % (m, n, "    " * (depth + 1), m), 'm2.put("%s", %s)' % (r.choice("abc"), n), 'm2.put("a", m2.get_or("a", 0) + 1)',
            "m3.put(%s, %s)" % (self.truth(), self.truth()), "if m3.get_or(%s, true) { v1 += 1 }" % self.truth(), "if s1.add(%s) { v1 += 1 }" % self.small(), "if s1.has(%s) { v1 += 3 }" % self.small(),
            "if s1.remove(%s) { v1 += 2 }" % self.small(), "if %s.len() > 90 { %s.clear() }" % (m, m), "sl[%s & 3] ^= %s" % (n, n), "sl.push(%s)" % n, "for y%d in sl { v1 = v1 * 3 + y%d }" % (self.count, self.count),
            "o1 = tray1(%s)" % small, "o1 = Tray(%s)" % small, "l2 = nums(%s)" % small, "l2 = [%s]" % n, "o1 = turned(o1, %s)" % small, "h1.add(%s)" % n, "l1[%s & 3] = %s" % (n, n), "l2.push(%s)" % n,
            "o1.b += 1"]))

    def text(self):
        if not self.in_main:
            for name, kind, init in MADE_NAMES:
                self.put(0, "var %s: %s = %s" % (name, kind, init))
        out = Function.text(self)
        end = "".join(" ^ %s" % x for x in ("o1.a", "o1.b * 3", "h1.a", "h1.b * 5", "l1.sum()", "l2.sum()", "l2.len()", "m1.len()", "m1.get_or(3, 1)", "m1.get_or(5, 1) * 3", 'm2.get_or("a", 7)', 'm2.get_or("c", 9)',
                                            "s1.len()", "sl[1]", "sl.len()", "sm.len()", "sm.get_or(1, 4)", "sumv(l1.view())"))
        at = out.rindex("\n}")
        self.lines = []
        self.put(0, "if m3.get_or(true, false) { v1 += 1 }")
        self.put(0, "if s1.has(3) { v1 += 2 }")
        back = out.rindex("    return ")
        return out[:back] + "\n".join(self.lines) + "\n" + out[back:at] + end + out[at:]


def made(seed):
    """The fifth stream, in locals of the turns."""
    rnd = random.Random("made%d" % seed)
    head, shapes = [MADE], []
    for k in range(10):
        head.append(Made(rnd, "sum%d" % k, 0, [], True).text())
        shapes.append("c.add(sum%d() %% 1000)" % k)
    return "".join(head), shapes


GLOBALS = """object Page { var n: Int
    init() { self.n = 0 } }
val P: [shared Page] = [shared Page(), shared Page()]
val GA = [4, 5, 6]
val GG = [[1, 2], [3, 4, 5]]
var T = 0
func hit(p: shared Page) { p.n += 1 }
func tick0(k: Int) -> Int { T = (T * 5 + (k & 1023)) % 100003
    return T }
func tick1(k: Int) -> Int { if k > 2 { T += 7 }
    return T & 65535 }
"""
IN_MAIN = 4


def in_main(args, picks=None):
    """What loops of `main` leave in globals. `picks`: of the fourth stream
    (`Rows`) or of the fifth (`Made`)."""
    ironc, workdir, seed = args
    works = 1 if picks else IN_MAIN   # (what is done before the loop has a limit)
    name = {None: "main", Rows: "picks", Made: "makes"}[picks]
    rnd = random.Random("%s%d" % (name, seed))
    more = {None: ("", [], ""), Rows: (ROWS, ROW_NAMES, LENDS), Made: (MADE, MADE_NAMES, "")}[picks]
    text = GLOBALS + more[0] + "".join("var %s: %s = %s\n" % x for x in more[1]) + more[2] + "".join("var R%d = 0\n" % k for k in range(works))
    for k in range(works):
        f = (picks or Function)(rnd, "work%d" % k, 0, [], True)
        f.ticks, f.in_main = not picks, bool(picks)
        text += f.text()
    first = "".join("    R%d = work%d()\n    R%d = (R%d ^ T) & 1048575\n" % (k, k, k, k) for k in range(works))
    path = os.path.join(workdir, "%s%d" % (name, seed))

    def write(end, turn):
        with open(path + end, "w") as out:
            out.write(text + "func turn(i: Int) {\n%s}\nfunc main() {\n%s    for i in range(2) parallel { turn(i) }\n    println(\"\")\n    println(\"%s\")\n}\n"
                      % (turn, first, " ".join("{R%d}" % k for k in range(works))))
        return path + end
    b = ends.run([ironc, "build", "--borrow-check=off", write(".iron", "    hit(P[i])\n"), "-o", path])
    if b.returncode:
        return seed, 0, 0, ["seed %d of main: does not build: %s" % (seed, (b.stdout + b.stderr)[:1500])]
    got = ends.run([path])
    if got.returncode:
        return seed, 0, 0, ["seed %d of main: does not run: %s" % (seed, got.stderr[:500])]
    want = got.stdout.strip().split("\n")[-1].split()
    ask = "    if R%d == %s { hit(P[%s]) } else { hit(P[%s]) }\n"
    own = ends.run([ironc, "check", "--borrow-check=off",
                    write("_own.iron", "".join(ask % (k, want[k], "i", "i / 4") for k in range(works)))])
    race = ends.run([ironc, "check", "--borrow-check=off", write("_race.iron", ask % (seed % works, want[seed % works], "i / 4", "i"))])
    bad = ["seed %d of main: %s" % (seed, own.stdout[:300] + own.stderr[:600])] if own.returncode else []
    if race.returncode and "E0380" not in race.stdout + race.stderr:
        bad.append("seed %d of main, race: %s" % (seed, (race.stdout + race.stderr)[:600]))
    if not bad:
        for end in ("", ".exe", ".iron", "_own.iron", "_race.iron"):   # (the program is a .exe on Windows)
            if os.path.exists(path + end):
                os.remove(path + end)
    return seed, 1, int(race.returncode != 0), bad


def picks(args):
    return in_main(args, Rows)


def makes(args):
    return in_main(args, Made)


def judge(args):
    ironc, workdir, seed, make = args
    head, shapes = make(seed)
    name = "%s%d" % ({program: "numbers", boxes: "boxes", rows: "rows", made: "made"}[make], seed)
    got, why = ends.numbers(ironc, workdir, shapes, name, ends.HEAD + head)
    if got is None:
        return seed, 0, 0, ["%s: does not run: %s" % (name, why[:1500])]
    own, why = ends.refused(ironc, workdir, shapes, got, False, name, ends.HEAD + head)
    race, why2 = ends.refused(ironc, workdir, shapes, got, True, name, ends.HEAD + head)
    if own is None or race is None:
        return seed, 0, 0, ["%s: %s" % (name, why or why2)]
    if not own:
        for end in ("", ".exe", ".iron", "_own.iron", "_race.iron"):
            path = os.path.join(workdir, name + end)
            if os.path.exists(path):
                os.remove(path)
    return seed, len(shapes), len(race), ["%s: sum%d has another number in the pass" % (name, k) for k in sorted(own)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("workdir")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--count", type=int, default=8)
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    os.makedirs(a.workdir, exist_ok=True)
    work = [(os.path.abspath(a.ironc), a.workdir, seed) for seed in range(a.seed, a.seed + a.count)]
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        got = list(pool.map(judge, [w + (make,) for w in work for make in (program, boxes, rows, made)])) + list(pool.map(in_main, work)) + list(pool.map(picks, work)) + list(pool.map(makes, work))
    bad = [b for _, _, _, x in got for b in x]
    n = len(work)
    for name, part in (("what a number picks, in turns", got[2:4 * n:4]), ("what a number picks, in main", got[-2 * n:-n]), ("what a loop makes, in turns", got[3:4 * n:4]), ("what a loop makes, in main", got[-n:])):
        print("%s: %d of %d followed" % (name, sum(x[2] for x in part), sum(x[1] for x in part)))
    for b in bad:
        print(b)
    count, followed = sum(x[1] for x in got), sum(x[2] for x in got)
    if not bad and followed * 3 < count:
        bad.append("")
        print("only %d of %d functions are followed" % (followed, count))
    print("turn_number_fuzz %s: %d functions of %d programs, %d followed, %d wrong"
          % ("FAILED" if bad else "OK", count, len(work), followed, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
