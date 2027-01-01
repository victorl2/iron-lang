#!/usr/bin/env python3
"""A pointer into the value of an interface place, made by another function (#2278).

usage: iface_pointer_route_matrix.py <ironc> [name part]

Rows are the ways the pointer reaches `main` (a getter, a function that is
given the object, a global's result, through two functions, kept by a callee in
an object, inside a tuple or an optional, ...), columns what happens to the
place before the pointer is read. A second table has an object that keeps a
pointer into a value of its own and the orders its methods are called in.

Each cell says whether the pointer is stale when it is read. A stale one must
stop the program built with the checker off, and be rejected with E0376 in the
modes `on` and `strict`; any other program must be accepted, and run to its
end. The rows of STOPPED are stopped at run time although the pointer is good
(#2125: the caller hands a method no generation for what it returns): there a
stop is counted, not failed. KNOWN names the cells the checker answers wrongly,
with the issue; one that got right without leaving KNOWN fails too.
"""
import concurrent.futures
import os
import subprocess
import sys
import tempfile

HEADER = """
object Part { val w: Int }
object Cell {
    val v: Int
    val marks: [Int]
    val part: Part
}
interface Shape {
    func cell() -> *Cell
}
object Circle impl Shape {
    val c: Cell
    func cell() -> *Cell { return self.c }
}
object Square impl Shape {
    val pad: Int
    val k: Cell
    func cell() -> *Cell { return self.k }
}
func mk(n: Int) -> Shape {
    if n % 2 == 0 { return Circle(Cell(n, [n, n], Part(n))) }
    return Square(4096, Cell(n, [n], Part(n)))
}
object Holder {
    var a: Shape
    var b: Shape
    var n: Int
    init(x: Int) {
        self.a = mk(x)
        self.b = mk(x + 1)
        self.n = x
    }
    func get() -> *Cell { return self.a.cell() }
    func turn(x: Int) { self.a = mk(x) }
    func turn_b(x: Int) { self.b = mk(x) }
}
func turn_of(var h: Holder, x: Int) { h.a = mk(x) }
"""

# name: (declarations, setup, the pointer, the read of `p`)
OBJECT = {
    "getter": ("", "h.get()", "p.v"),
    "given var": ("func f(var h: Holder) -> *Cell { return h.a.cell() }", "f(h)", "p.v"),
    "two functions": ("func g(var h: Holder) -> *Cell { return h.get() }\nfunc f(var h: Holder) -> *Cell { return g(h) }",
                      "f(h)", "p.v"),
    "bound first": ("func f(var h: Holder) -> *Cell {\n    val q = h.a.cell()\n    return q\n}", "f(h)", "p.v"),
    "one of two": ("func f(var h: Holder, b: Bool) -> *Cell {\n    if b { return h.get() }\n    return h.b.cell()\n}",
                   "f(h, h.n > 0)", "p.v"),
    "deeper": ("func f(var h: Holder) -> *Part { return h.a.cell().part }", "f(h)", "p.w"),
    "in a tuple": ("func f(var h: Holder) -> (*Cell, Int) { return (h.a.cell(), 1) }\nfunc rd(q: (*Cell, Int)) -> Int {\n    val (a, b) = q\n    return a.v + b\n}", "f(h)", "rd(p)"),
    "in an object": ("object Ref { val p: *Cell }\nfunc f(var h: Holder) -> Ref { return Ref(h.a.cell()) }",
                     "f(h)", "p.p.v"),
    "optional": ("func f(var h: Holder) -> ?*Cell {\n    if h.n > 100 { return null }\n    return h.a.cell()\n}\n"
                 "func rd(q: ?*Cell) -> Int {\n    if q != null { return q.v }\n    return 0\n}", "f(h)", "rd(p)"),
    "by an init": ("object Ref {\n    val p: *Cell\n    init(var h: Holder) { self.p = h.a.cell() }\n}", "Ref(h)", "p.p.v"),
    "by an interface": ("interface Src { func pick(var h: Holder) -> *Cell }\n"
                        "object S1 impl Src {\n    val n: Int\n    func pick(var h: Holder) -> *Cell { return h.a.cell() }\n}\n"
                        "object S2 impl Src {\n    val n: Int\n    func pick(var h: Holder) -> *Cell { return h.a.cell() }\n}\n"
                        "func src(n: Int) -> Src {\n    if n > 0 { return S1(1) }\n    return S2(2)\n}",
                        "src(h.n).pick(h)", "p.v"),
    "recursive": ("func f(var h: Holder, n: Int) -> *Cell {\n    if n == 0 { return h.a.cell() }\n    return f(h, n - 1)\n}",
                  "f(h, 3)", "p.v"),
    "a lambda": ("", "(func() -> *Cell { return h.get() })()", "p.v"),
}
CHANGES = {
    "field assigned": ("h.a = mk(5)", True),
    "object assigned": ("h = Holder(4)", True),
    "by a method": ("h.turn(5)", True),
    "by a function": ("turn_of(h, 5)", True),
    "in a branch": ("if h.n > 0 { h.a = mk(5) }", True),
    "taken again": ("h.a = mk(5)\n    p = {make}", False),
    "read before": ("println(\"{{{read}}}\")\n    h.a = mk(5)", False),
    "other field": ("h.n = 7", False),
    "other place": ("h.turn_b(7)", False),
}


def object_programs():
    for name, (decls, make, read) in OBJECT.items():
        for change, (text, stale) in CHANGES.items():
            # It may be a pointer into the other place: rightly refused, and
            # good in the run.
            if (name, change) == ("one of two", "other place"):
                continue
            text = text.format(make=make, read=read) if "{" in text and change in ("taken again", "read before") else text
            end = f'    println("{{{read}}}")\n' if change != "read before" else ""
            word = "var" if change == "taken again" else "val"
            yield (f"{name} / {change}", stale,
                   f"{HEADER}\n{decls}\nfunc main() {{\n    var h = Holder(2)\n    {word} p = {make}\n"
                   f"    {text}\n{end}    println(\"{{h.n}}\")\n}}\n")


# Places of other roots: (declarations, before, make, {change: text})
ROOTS = {
    "global": ("var g: Shape = mk(2)\nvar g2: Shape = mk(4)\nfunc get() -> *Cell { return g.cell() }\n"
               "func put(n: Int) { g = mk(n) }\nfunc put2(n: Int) { g2 = mk(n) }", "", "get()",
               {"assigned": "g = mk(5)", "by a function": "put(5)", "other": "put2(5)"}),
    "field of a global": ("var g: Holder = Holder(2)\nfunc get() -> *Cell { return g.a.cell() }\n"
                          "func put(n: Int) { g.a = mk(n) }\nfunc whole(n: Int) { g = Holder(n) }\n"
                          "func other(n: Int) { g.b = mk(n) }", "", "get()",
                          {"assigned": "g.a = mk(5)", "by a function": "put(5)", "whole": "whole(5)",
                           "by a method": "g.turn(5)", "other": "other(5)"}),
    "getter of a global": ("var g: Holder = Holder(2)\nfunc get() -> *Cell { return g.get() }", "", "get()",
                           {"by a method": "g.turn(5)", "other": "g.turn_b(5)"}),
    "element": ("object Row {\n    var xs: [Shape; 3]\n    init() { self.xs = [mk(2), mk(3), mk(4)] }\n"
                "    func first() -> *Cell { return self.xs[0].cell() }\n"
                "    func put(i: Int, n: Int) { self.xs[i] = mk(n) }\n}", "var r = Row()", "r.first()",
                {"assigned": "r.xs[0] = mk(5)", "other": "r.xs[1] = mk(5)", "by a method": "r.put(0, 5)"}),
    "of a field": ("object Outer {\n    var h: Holder\n    init() { self.h = Holder(2) }\n"
                   "    func get() -> *Cell { return self.h.get() }\n}", "var o = Outer()", "o.get()",
                   {"assigned": "o.h.a = mk(5)", "whole": "o.h = Holder(4)", "by a method": "o.h.turn(5)",
                    "other": "o.h.turn_b(5)"}),
    "nested": ("interface Ringed {\n    func cell() -> *Cell\n    func grow(n: Int)\n    func note(n: Int)\n}\n"
               "object Ring impl Ringed {\n    var inner: Shape\n    var n: Int\n"
               "    init(x: Int) {\n        self.inner = mk(x)\n        self.n = x\n    }\n"
               "    func cell() -> *Cell { return self.inner.cell() }\n    func grow(n: Int) { self.inner = mk(n) }\n"
               "    func note(n: Int) { self.n = n }\n}", "var s: Ringed = Ring(2)", "s.cell()",
               {"replaced inside": "s.grow(5)", "other": "s.note(5)", "assigned": "s = Ring(4)"}),
    "nested in a variable": ("object Ring {\n    var inner: Shape\n    var n: Int\n"
                             "    init(x: Int) {\n        self.inner = mk(x)\n        self.n = x\n    }\n"
                             "    func cell() -> *Cell { return self.inner.cell() }\n"
                             "    func grow(n: Int) { self.inner = mk(n) }\n    func note(n: Int) { self.n = n }\n}",
                             "var s = Ring(2)", "s.cell()", {"replaced inside": "s.grow(5)", "other": "s.note(5)"}),
    "shared": ("", "var s = shared Holder(2)", "s.a.cell()",
               {"handle assigned": "s = shared Holder(4)", "assigned": "s.a = mk(5)", "other": "s.n = 3"}),
    "shared getter": ("", "var s = shared Holder(2)", "s.get()",
                      {"handle assigned": "s = shared Holder(4)", "by a method": "s.turn(5)", "other": "s.turn_b(5)"}),
    "shared kept": ("", "var s = shared Holder(2)\n    val kept = s", "s.a.cell()",
                    {"handle assigned": "s = shared Holder(4)\n    println(\"{kept.n}\")"}),
    "kept in another": ("object Hub {\n    var p: ?*Cell\n    init() { self.p = null }\n"
                        "    func read() -> Int {\n        val q = self.p\n        if q != null { return q.v }\n        return 0\n    }\n}\n"
                        "func keep(var hub: Hub, var h: Holder) { hub.p = h.a.cell() }",
                        "var h = Holder(2)\n    var hub = Hub()\n    keep(hub, h)", None,
                        {"assigned": "h.a = mk(5)", "by a method": "h.turn(5)", "other": "h.turn_b(5)"}),
}


def root_programs():
    for name, (decls, before, make, changes) in ROOTS.items():
        for change, text in changes.items():
            read = "p.v" if make else "hub.read()"
            bind = f"val p = {make}" if make else ""
            yield (f"{name} / {change}", change != "other" and name != "shared kept",
                   f"{HEADER}\n{decls}\nfunc main() {{\n    {before}\n    {bind}\n    {text}\n"
                   f"    println(\"{{{read}}}\")\n}}\n")


BOOK = """
object Book {
    var sh: Shape
    var p: ?*Cell
    var n: Int
    init(n: Int) {
        self.sh = mk(n)
        self.p = null
        self.n = n
    }
    func mark() { self.p = self.sh.cell() }
    func maybe(b: Bool) { if b { self.mark() } }
    func turn(n: Int) { self.sh = mk(n) }
    func clear() { self.p = null }
    func fresh(n: Int) {
        self.turn(n)
        self.mark()
    }
    func drop_then(n: Int) {
        self.clear()
        self.turn(n)
    }
    func read() -> Int {
        val q = self.p
        if q != null { return q.v }
        return 0
    }
    func peek() -> Int { return self.read() + 1 }
    func has() -> Bool { return self.p != null }
    func count() -> Int { return self.n }
    func last(n: Int) -> Int {
        val r = self.read()
        self.turn(n)
        return r
    }
    func after(n: Int) -> Int {
        self.turn(n)
        return self.read()
    }
    func looks(n: Int) -> Int {
        var r = 0
        for i in range(n) {
            r += self.read()
            self.turn(i)
        }
        return r
    }
    func early(b: Bool) {
        if b { return }
        self.p = null
    }
    func gives() -> ?*Cell { return self.p }
}
"""
R = "println(\"{b.read()}\")"
ORDERS = {
    "mark turn read": ["b.mark()", "b.turn(5)", R],
    "mark turn peek": ["b.mark()", "b.turn(5)", "println(\"{b.peek()}\")"],
    "mark turn has": ["b.mark()", "b.turn(5)", "println(\"{b.has()} {b.count()} {b.n}\")"],
    "mark turn turn": ["b.mark()", "b.turn(5)", "b.turn(6)", "println(\"{b.count()}\")"],
    "mark turn mark read": ["b.mark()", "b.turn(5)", "b.mark()", R],
    "mark turn clear read": ["b.mark()", "b.turn(5)", "b.clear()", R],
    "mark fresh read": ["b.mark()", "b.fresh(5)", R],
    "mark drop_then read": ["b.mark()", "b.drop_then(5)", R],
    "mark last": ["b.mark()", "println(\"{b.last(5)}\")"],
    "mark last read": ["b.mark()", "println(\"{b.last(5)}\")", R],
    "mark after": ["b.mark()", "println(\"{b.after(5)}\")"],
    "mark looks": ["b.mark()", "println(\"{b.looks(3)}\")"],
    "mark turn early read": ["b.mark()", "b.turn(5)", "b.early(b.n > 0)", R],
    "mark turn maybe": ["b.mark()", "b.turn(5)", "b.maybe(b.n < 0)", R],
    "mark assigned read": ["b.mark()", "b.sh = mk(5)", R],
    "mark assigned field": ["b.mark()", "b.sh = mk(5)", "b.p = null", R],
    "mark assigned mark": ["b.mark()", "b.sh = mk(5)", "b.p = b.sh.cell()", R],
    "stored here": ["b.p = b.sh.cell()", "b.turn(5)", R],
    "stored here, unread": ["b.p = b.sh.cell()", "b.turn(5)", "println(\"{b.count()}\")"],
    "loop": ["for i in range(4) {\n        b.turn(i)\n        b.mark()\n        println(\"{b.read()}\")\n    }"],
    "loop, read first": ["b.mark()", "for i in range(4) {\n        println(\"{b.read()}\")\n        b.turn(i)\n    }"],
    "loop, read then set": ["b.mark()", "for i in range(4) {\n        println(\"{b.read()}\")\n        b.turn(i)\n        b.mark()\n    }"],
    "given out": ["b.mark()", "val q = b.gives()", "b.turn(5)", "if q != null { println(\"{q.v}\") }"],
    "given out, unread": ["b.mark()", "val q = b.gives()", "b.turn(5)", "println(\"{b.n}\")"],
    "new object": ["b.mark()", "b.turn(5)", "b = Book(4)", R],
}


# The orders in which a stale pointer is read.
STALE = {"mark turn read", "mark turn peek", "mark last read", "mark after", "mark looks", "mark turn early read",
         "mark turn maybe", "mark assigned read", "stored here", "loop, read first", "given out"}


def order_programs():
    for name, lines in ORDERS.items():
        body = "\n    ".join(lines)
        yield f"object / {name}", name in STALE, f"{HEADER}{BOOK}\nfunc main() {{\n    var b = Book(2)\n    {body}\n}}\n"


# A function that is given the object: what it reads of it, and sets.
GIVEN = """
func counts(var b: Book) -> Int { return b.count() }
func counts2(var b: Book) -> Int { return counts(b) + 1 }
func reads(var b: Book) -> Int { return b.read() }
func turns(var b: Book) { b.turn(6) }
func marks(var b: Book) { b.p = b.sh.cell() }
func again(var b: Book) {
    b.turn(6)
    b.mark()
}
func clears(var b: Book) { b.p = null }
func maybe(var b: Book, k: Int) {
    match k {
        1 -> { return }
        else -> { b.p = null }
    }
}
func while_set(var b: Book, k: Int) {
    var i = 0
    while i < k {
        b.p = null
        i += 1
    }
}
func breaks(var b: Book, k: Int) {
    while true {
        if k == 0 { break }
        b.p = null
        break
    }
}
func some(var b: Book, k: Int) {
    if k == 1 { b.clear() } elif k == 2 { b.clear() }
}
func anew(var b: Book) { b = Book(3) }
func late(var b: Book) -> Int { return b.after(5) }
func copies(var b: Book) -> Book { return b.copy() }
object Bag {
    var q: ?*Cell
    init() { self.q = null }
}
func moves(var b: Book, var g: Bag) { g.q = b.p }
object Out {
    var b: Book
    init() { self.b = Book(2) }
}
object Wide {
    var sh: Shape
    var p1: ?*Cell
    var p2: ?*Cell
    var p3: ?*Cell
    var p4: ?*Cell
    var p5: ?*Cell
    var p6: ?*Cell
    var p7: ?*Cell
    var p8: ?*Cell
    init() {
        self.sh = mk(2)
        self.p1 = null
        self.p2 = null
        self.p3 = null
        self.p4 = null
        self.p5 = null
        self.p6 = null
        self.p7 = null
        self.p8 = null
    }
    func mark() { self.p8 = self.sh.cell() }
    func turn(n: Int) { self.sh = mk(n) }
    func read() -> Int {
        val q = self.p8
        if q != null { return q.v }
        return 0
    }
}
object Ender {
    var sh: Shape
    var p: ?*Cell
    init() {
        self.sh = mk(2)
        self.p = null
    }
    func mark() { self.p = self.sh.cell() }
    func turn(n: Int) { self.sh = mk(n) }
    func count() -> Int {
        if self.p == null { return 0 }
        return 1
    }
    func clear() { self.p = null }
    drop {
        val q = self.p
        if q != null { println("{q.v}") }
    }
}
func replaces(var b: Ender) { b = Ender() }
"""
# (Refused where it is written: in the program of its own cell only.)
WITHIN = """func within(var b: Book) -> Int {
    b.mark()
    b.turn(5)
    return b.read()
}
"""
MT = ["var b = Book(2)", "b.mark()", "b.turn(5)"]
ET = ["var b = Ender()", "b.mark()", "b.turn(5)"]
Q = "if q != null { println(\"{q.v}\") }"
KEPT = {   # name: (lines, stale)
    "marked by a function": (["var b = Book(2)", "marks(b)", "b.turn(5)", R], True),
    "read by a function": (MT + ["println(\"{reads(b)}\")"], True),
    "counted by a function": (MT + ["println(\"{counts(b)}\")"], False),
    "counted by two": (MT + ["println(\"{counts2(b)}\")"], False),
    "turned by a function": (["var b = Book(2)", "b.mark()", "turns(b)", "turns(b)", "println(\"{b.n}\")"], False),
    "turned by a function, read": (["var b = Book(2)", "b.mark()", "turns(b)", R], True),
    "marked again by a function": (MT + ["again(b)", "again(b)", R], False),
    "cleared by a function": (MT + ["clears(b)", R], False),
    "cleared in one arm": (MT + ["maybe(b, 1)", R], True),
    "cleared in a loop": (MT + ["while_set(b, 0)", R], True),
    "cleared after a break": (MT + ["breaks(b, 0)", R], True),
    "cleared in an elif": (MT + ["some(b, 3)", R], True),
    "replaced by a function": (MT + ["anew(b)", R], False),
    "within a function": (["var b = Book(2)", "println(\"{within(b)}\")"], True),
    "late in a function": (["var b = Book(2)", "b.mark()", "println(\"{late(b)}\")"], True),
    "copied by a function": (MT + ["var c = copies(b)", "println(\"{c.read()}\")"], True),
    "moved by a function": (MT + ["var g = Bag()", "moves(b, g)", "val q = g.q", Q], True),
    "moved, then turned": (["var b = Book(2)", "var g = Bag()", "b.mark()", "moves(b, g)", "b.turn(5)", "val q = g.q", Q], True),
    "in a list": (["var bs: [Book] = [Book(2)]", "bs[0].mark()", "bs[0].turn(5)", "println(\"{bs[0].read()}\")"], True),
    "in a list, counted": (["var bs: [Book] = [Book(2)]", "bs[0].mark()", "bs[0].turn(5)", "println(\"{bs[0].count()}\")"], False),
    "in a field": (["var o = Out()", "o.b.mark()", "o.b.turn(5)", "println(\"{o.b.read()}\")"], True),
    "in a field, counted": (["var o = Out()", "o.b.mark()", "o.b.turn(5)", "println(\"{o.b.count()}\")"], False),
    "shared": (["val b = shared Book(2)", "b.mark()", "b.turn(5)", R], True),
    "shared, counted": (["val b = shared Book(2)", "b.mark()", "b.turn(5)", "println(\"{b.count()}\")"], False),
    "nine fields": (["var b = Wide()", "b.mark()", "b.turn(5)", R], True),
    "dropped at the end": (ET + ["println(\"{b.count()}\")"], True),
    "dropped, cleared before": (ET + ["b.clear()", "println(\"{b.count()}\")"], False),
    "dropped by a function": (ET + ["replaces(b)", "println(\"{b.count()}\")"], True),
    "dropped by an assignment": (ET + ["b = Ender()", "println(\"{b.count()}\")"], True),
}


def kept_programs():
    for name, (lines, stale) in KEPT.items():
        body = "\n    ".join(lines)
        yield f"kept / {name}", stale, f"{HEADER}{BOOK}{GIVEN}{WITHIN if 'within(' in body else ''}\nfunc main() {{\n    {body}\n}}\n"


# What a method does with the pointer the object keeps: (method, use, stale).
# Each program sets `b.p`, replaces nothing itself unless `use` says so, and
# ends with a read of what `use` leaves.
M = "b.p = b.sh.cell()"
READ2 = "func read2() -> Int {\n val q = self.p2\n if q != null { return q.v }\n return 0\n}\n"
SETS = ("func perhaps(k: Bool) { if k { self.mark() } }\nfunc mret() -> Int {\n self.p = self.sh.cell()\n return 1\n}\n")
OWN = {
    "copied, replaced, read": ("func f() -> Int {\n val q = self.p\n self.sh = mk(5)\n if q != null { return q.v }\n return 0\n}",
                               ["println(\"{b.f()}\")"], True),
    "copied, read, replaced": ("func f() -> Int {\n var r = 0\n if self.p != null { r = self.p.v }\n self.sh = mk(5)\n return r\n}",
                               ["println(\"{b.f()}\")"], False),
    "read by a method, replaced": ("func f() -> Int {\n val r = self.read()\n self.sh = mk(5)\n self.p = null\n return r\n}",
                                   ["println(\"{b.f()}\")", R], False),
    "in a tuple": ("func f() -> Int {\n val (q, k) = (self.p, 1)\n self.sh = mk(5)\n if q != null { return q.v + k }\n return 0\n}",
                   ["println(\"{b.f()}\")"], True),
    "by its getter": ("func f() -> Int {\n val q = self.gives()\n self.sh = mk(5)\n if q != null { return q.v }\n return 0\n}",
                      ["println(\"{b.f()}\")"], True),
    "stored as it was": ("func f() { self.p = self.p }", ["b.f()", "b.sh = mk(5)", R], True),
    "saved and put back": ("func f() {\n val q = self.p\n self.p = null\n self.p = q\n}", ["b.f()", "b.sh = mk(5)", R], True),
    "moved to another field": ("func f() {\n self.p2 = self.p\n self.p = null\n}\nfunc read2() -> Int {\n val q = self.p2\n"
                               " if q != null { return q.v }\n return 0\n}", ["b.f()", "b.sh = mk(5)", "println(\"{b.read2()}\")"], True),
    "moved, the first read": ("func f() {\n self.p2 = self.p\n self.p = null\n}", ["b.f()", "println(\"{b.read()}\")"], False),
    "stored, then replaced": ("func f() {\n self.p = self.sh.cell()\n self.sh = mk(5)\n}", ["b.f()", R], True),
    "stored, then replaced by a defer": ("func f() {\n defer self.turn(5)\n self.p = self.sh.cell()\n}", ["b.f()", R], True),
    "replaced, then stored": ("func f() {\n self.sh = mk(5)\n self.p = self.sh.cell()\n self.n = 3\n}", ["b.f()", "b.f()", R], False),
    "never names self": ("func f() -> Int { return 1 }", ["b.sh = mk(5)", "println(\"{b.f()}\")"], False),
    "refreshed when needed": ("func f(n: Int) {\n if n == self.n { return }\n self.sh = mk(n)\n self.p = self.sh.cell()\n self.n = n\n}",
                              ["b.f(3)", "b.f(3)", "b.f(4)", R], False),
    "refreshed in an if": ("func f(n: Int) {\n if n != self.n {\n  self.sh = mk(n)\n  self.p = self.sh.cell()\n }\n}",
                           ["b.f(3)", "b.f(4)", R], False),
    "refreshed in a loop": ("func f(n: Int) {\n for i in range(n) {\n  self.sh = mk(i)\n  self.p = self.sh.cell()\n }\n}",
                            ["b.f(3)", "b.f(4)", R], False),
    "refreshed in a loop, too early": ("func f(n: Int) {\n for i in range(n) {\n  self.p = self.sh.cell()\n  self.sh = mk(i)\n }\n}",
                                       ["b.f(3)", R], True),
    "recursive": ("func f(k: Int) -> Int {\n if k == 0 { return self.n }\n return self.f(k - 1)\n}",
                  ["b.sh = mk(5)", "println(\"{b.f(3)}\")"], False),
    "recursive, read at the end": ("func f(k: Int) -> Int {\n if k == 0 { return self.read() }\n return self.f(k - 1)\n}",
                                   ["b.sh = mk(5)", "println(\"{b.f(3)}\")"], True),
    "given a number of its own": ("func f(k: Int) -> Int { return self.n + k }", ["b.sh = mk(5)", "println(\"{b.f(b.n)}\")"], False),
    "a copy of the object": ("func f() {}", ["var c = b.copy()", "b.sh = mk(5)", "println(\"{c.read()}\")"], True),
    "a copy, counted": ("func f() {}", ["var c = b.copy()", "b.sh = mk(5)", "println(\"{c.count()}\")"], False),
    "left by break": ("func f() {\n while true {\n  self.sh = mk(5)\n  break\n }\n}", ["b.f()", R], True),
    "read under another name": ("func f(var o: Holder) -> Int {\n val q = self.p\n o.turn(5)\n if q != null { return q.v }\n return 0\n}",
                                ["var h = Holder(2)", "b.p = h.a.cell()", "println(\"{b.f(h)}\")"], True),
    # Cleared, and stored again by something that is not an assignment here.
    **{f"cleared, stored by {name}, replaced": (f"{SETS}func f(k: Bool) {{\n self.p = null\n {how}\n self.sh = mk(5)\n}}",
                                                ["b.f(b.n > 0)", R], True)
       for name, how in (("a call under a condition", "self.perhaps(k)"), ("a call with a result", "val z = self.mret()"),
                         ("a call in a text", "println(\"{self.mret()}\")"), ("a setter of the field", "setp(self.p, self.sh.cell())"))},
    "stored, cleared, replaced": ("func f() {\n self.p = self.sh.cell()\n self.wipe()\n}\nfunc wipe() { self.p = null }",
                                  ["b.f()", "b.sh = mk(5)", R], False),
    # A `defer` runs at the end of its block.
    "replaced by the defer of an inner block": ("func f() -> Int {\n if self.n > 0 { defer self.turn(5) }\n return self.read()\n}",
                                                ["println(\"{b.f()}\")"], True),
    "replaced by the defer of a loop": ("func f() -> Int {\n for i in range(2) { defer self.turn(5) }\n return self.read()\n}",
                                        ["println(\"{b.f()}\")"], True),
    "two defers, the pointer is made first": ("func f() {\n defer self.turn(5)\n defer self.mark()\n self.p = null\n}", ["b.f()", R], True),
    "two defers, the pointer is made last": ("func f() {\n defer self.mark()\n defer self.turn(5)\n self.p = null\n}", ["b.f()", R], False),
    "made again by a defer": ("func f(k: Int) {\n defer self.mark()\n self.sh = mk(k)\n}", ["b.f(3)", "b.f(4)", R], False),
    # Given to a callee under another type.
    "given as an interface, by a function": ("func f() {}", ["b.sh = mk(5)", "println(\"{pk(b)}\")"], True),
    "given by its address": ("func f() -> Int { return rp(self) }", ["b.sh = mk(5)", "println(\"{b.f()}\")"], True),
    # Copied from one field to another.
    "stored in one field and copied to another": ("func f() {\n self.p2 = self.sh.cell()\n self.p = self.p2\n}",
                                                  ["b.f()", "b.sh = mk(5)", R], True),
    "copied to another field, then cleared": (f"{READ2}func f() {{\n self.p = self.sh.cell()\n self.p2 = self.p\n self.turn(5)\n self.p = null\n}}",
                                              ["b.f()", "println(\"{b.read2()}\")"], True),
    "copied to another field after a loop": (f"{READ2}func f(k: Int) {{\n for i in range(k) {{ self.p = self.sh.cell() }}\n self.p2 = self.p\n"
                                             " self.turn(5)\n self.p = null\n}", ["b.f(2)", "println(\"{b.read2()}\")"], True),
    "copied to another field, and that one read here": ("func f() -> Int {\n self.p2 = self.p\n self.sh = mk(5)\n val q = self.p2\n"
                                                        " if q != null { return q.v }\n return 0\n}", ["println(\"{b.f()}\")"], True),
    "kept in an interface value": ("func f() {\n self.aux = Keeper(self.p)\n self.p = null\n}\nfunc ra() -> Int { return self.aux.held() }",
                                   ["b.f()", "b.sh = mk(5)", "println(\"{b.ra()}\")"], True),
    # One field stale and one good.
    "one stale, one good and read": (f"{READ2}func f() -> Int {{\n self.sh = mk(6)\n return self.read2()\n}}",
                                     ["b.sh = mk(5)", "b.p2 = b.sh.cell()", "println(\"{b.f()}\")"], True),
    "the first stored, the second left": (f"{READ2}func f() {{\n self.p2 = self.sh.cell()\n self.sh = mk(5)\n self.p = self.sh.cell()\n}}\n"
                                          "func g(k: Int) {\n self.sh = mk(k)\n self.p2 = self.sh.cell()\n}", ["b.f()", "b.g(6)", R], True),
    # A pointer into a value of another object, or from its field.
    "into another object, then replaced": ("func f(var h: Holder) {\n self.p = h.a.cell()\n h.a = mk(5)\n}", ["var h = Holder(2)", "b.f(h)", R], True),
    "into another object, then replaced by its method": ("func f(var h: Holder) {\n self.p = h.get()\n h.turn(5)\n}",
                                                         ["var h = Holder(2)", "b.f(h)", R], True),
    "into another object, replaced first": ("func f(var h: Holder) {\n h.turn(5)\n self.p = h.get()\n}", ["var h = Holder(2)", "b.f(h)", R], False),
    "into a global, then replaced": ("func f() {\n self.p = shelf.a.cell()\n shelf.a = mk(5)\n}", ["b.f()", R], True),
    "from the field of another object": ("func f(var o: Book) { self.p = o.p }", ["var o = Book(2)", "o.p = o.sh.cell()", "b.f(o)", "o.sh = mk(5)", R], True),
    "from the field of another object, that of this one replaced": (
        "func f(var o: Book) { self.p = o.p }", ["var o = Book(2)", "o.p = o.sh.cell()", "b.f(o)", "b.sh = mk(5)", R], False),
    "set by a function given the field": ("func f() { setp(self.p, self.sh.cell()) }", ["b.p = null", "b.f()", "b.sh = mk(5)", R], True),
    # A copy made by another function: any field may hold the pointer.
    "a copy made by a function": (READ2, ["b.p2 = b.p", "var c = dup(b)", "c.p = c.sh.cell()", "b.sh = mk(5)", "println(\"{c.read2()}\")"], True),
    "a copy made by a function, stale in one": (READ2, ["b.p2 = b.p", "var c = dup(b)", "b.sh = mk(5)", "c.p = c.sh.cell()",
                                                        "println(\"{c.read2()}\")"], True),
    "a copy made by a function, counted": ("func f() {}", ["var c = dup(b)", "b.sh = mk(5)", "println(\"{c.count()}\")"], False),
    "a copy put in an argument": ("func f() {}", ["var c = Book(2)", "put_copy(c, b)", "b.sh = mk(5)", "println(\"{c.read()}\")"], True),
    # A refresh whose result is used.
    # What an argument does before the call.
    "cleared, stored by an argument": (f"{SETS}func num(k: Int) {{}}\nfunc f() {{\n self.p = null\n self.num(self.mret())\n}}",
                                       ["b.f()", "b.sh = mk(5)", R], True),
    "left by a try in an argument": ("func f() -> Result[Int, String] {\n self.sh = mk(5)\n self.setk(try fails())\n return Result.Ok(1)\n}\n"
                                     "func setk(k: Int) { self.p = null }", ["val r = b.f()", R], True),
    # Stored by a way no summary follows: what it held may be there still.
    "stored by a closure called here": ("func f() {\n self.p = null\n val g = func() { self.p = self.sh.cell() }\n g()\n}",
                                        ["b.f()", "b.sh = mk(5)", R], True),
    "stored from a field of a local object": ("func f() {\n val o = Bag(self.sh.cell(), null)\n self.p = o.q\n}",
                                              ["b.p = null", "b.f()", "b.sh = mk(5)", R], True),
    "stored through a view": ("func f() {\n val v = self.ps.view_mut()\n v[0] = self.sh.cell()\n}\nfunc first() -> Int {\n"
                              " val q = self.ps[0]\n if q != null { return q.v }\n return 0\n}",
                              ["b.f()", "b.sh = mk(5)", "println(\"{b.first()}\")"], True),
    # Two parts of one object, or the object twice.
    "copied from field to field by a function": (READ2, ["cp(b.p, b.p2)", "b.sh = mk(5)", "println(\"{b.read2()}\")"], True),
    "swapped by a function": (READ2, ["swp(b.p, b.p2)", "b.sh = mk(5)", "println(\"{b.read2()}\")"], True),
    "given twice": (READ2, ["two(b, b)", "b.sh = mk(5)", "println(\"{b.read2()}\")"], True),
    # Handed out.
    "given to a variable": ("func f(var o: ?*Cell) { o = self.p }", ["var q: ?*Cell = null", "b.f(q)", "b.turn(5)", Q], True),
    "given to a variable, read before": ("func f(var o: ?*Cell) { o = self.p }", ["var q: ?*Cell = null", "b.f(q)", Q, "b.turn(5)"], False),
    "given to another field of its own": (f"{READ2}func f(var o: ?*Cell) {{ o = self.p }}", ["b.f(b.p2)", "b.turn(5)", "println(\"{b.read2()}\")"], True),
    "taken out": ("func f() -> ?*Cell {\n val q = self.p\n self.p = null\n return q\n}", ["val q = b.f()", "b.sh = mk(5)", Q], True),
    "taken out, and the object used": ("func f() -> ?*Cell {\n val q = self.p\n self.p = null\n return q\n}",
                                       ["val q = b.f()", Q, "b.sh = mk(5)", R], False),
    "from another object, which is cleared": ("func f(var o: Book) {\n o.p = o.sh.cell()\n self.p = o.gives()\n o.p = null\n}",
                                              ["var o = Book(2)", "b.p = null", "b.f(o)", "o.sh = mk(5)", R], True),
    "refreshed in a declaration": ("func f(k: Int) -> Int {\n val z = self.anew(k)\n val q = self.p\n if q != null { return q.v + z }\n return z\n}\n"
                                   "func anew(k: Int) -> Int {\n self.sh = mk(k)\n self.p = self.sh.cell()\n return k\n}",
                                   ["println(\"{b.f(3)} {b.f(4)}\")"], False),
}

OWN_TOP = """interface Reads { readonly func rr() -> Int }
patch object Book impl Reads { readonly func rr() -> Int {
    val q = self.p
    if q != null { return q.v }
    return 0
} }
interface Held { readonly func held() -> Int }
object Keeper impl Held {
    val q: ?*Cell
    readonly func held() -> Int {
        val q = self.q
        if q != null { return q.v }
        return 0
    }
}
var shelf: Holder = Holder(2)
func rd(r: Reads) -> Int { return r.rr() }
func pk(var b: Book) -> Int { return rd(b) }
func rp(b: *Book) -> Int { return b.rr() }
func setp(var q: ?*Cell, c: *Cell) { q = c }
func cp(x: ?*Cell, var y: ?*Cell) { y = x }
func swp(var x: ?*Cell, var y: ?*Cell) {
    val t = x
    x = y
    y = t
}
func two(var x: Book, var y: Book) { x.p2 = y.p }
func fails() -> Result[Int, String] { return Result.Err("no") }
object Bag {
    val q: ?*Cell
    val r: ?*Cell
}
func dup(var o: Book) -> Book { return o.copy() }
func put_copy(var b: Book, var o: Book) { b = o.copy() }
"""

# Two values, and a pointer into each: (lines, stale).
PAIR = """
object Inner {
    var p: ?*Cell
    var n: Int
    init() {
        self.p = null
        self.n = 1
    }
    func count() -> Int { return self.n }
    func read() -> Int {
        val q = self.p
        if q != null { return q.v }
        return 0
    }
}
object Pair {
    var inner: Inner
    var a: Shape
    var b: Shape
    var p: ?*Cell
    var q: ?*Cell
    init() {
        self.inner = Inner()
        self.a = mk(1)
        self.b = mk(2)
        self.p = null
        self.q = null
    }
    func sum() -> Int {
        var t = 0
        if self.p != null { t += self.p.v }
        if self.q != null { t += self.q.v }
        return t
    }
}
func step(var d: Pair, k: Int) {
    if k % 2 == 0 {
        d.a = mk(k)
        d.p = d.a.cell()
    } else {
        d.b = mk(k)
        d.q = d.b.cell()
    }
}
func drops(var d: Pair) { d.inner.p = null }
func puts(var d: Pair) { d.inner.p = d.a.cell() }
func turns(var d: Pair) { d.a = mk(5) }
func cross(var d: Pair, k: Int) {
    if k % 2 == 0 { d.a = mk(k) } else { d.b = mk(k) }
    d.p = d.a.cell()
}
"""
PAIRS = {
    "each with its own": (["for i in range(4) {", "    step(d, i)", "    println(\"{d.sum()}\")", "}"], False),
    "in an inner object, taken out": (["d.inner.p = d.a.cell()", "d.a = mk(5)", "d.inner.p = null", "println(\"{d.inner.count()}\")"], False),
    "in an inner object, made again": (["d.inner.p = d.a.cell()", "d.a = mk(5)", "d.inner.p = d.a.cell()", "println(\"{d.inner.read()}\")"], False),
    "in an inner object, taken out by a function": (["d.inner.p = d.a.cell()", "d.a = mk(5)", "drops(d)", "println(\"{d.inner.count()}\")"], False),
    "in an inner object, put by a function": (["puts(d)", "d.a = mk(5)", "println(\"{d.inner.read()}\")"], True),
    "in an inner object, put by a function, then replaced": (["d.inner.p = null", "puts(d)", "turns(d)", "println(\"{d.inner.read()}\")"], True),
    "in an inner object, left": (["d.inner.p = d.a.cell()", "d.a = mk(5)", "println(\"{d.inner.read()}\")"], True),
    "in an inner object, another left": (["d.p = d.a.cell()", "d.inner.p = d.a.cell()", "d.a = mk(5)", "d.inner.p = null", "println(\"{d.sum()}\")"], True),
    "one left behind": (["step(d, 0)", "step(d, 1)", "cross(d, 3)", "println(\"{d.sum()}\")"], True),
}


def own_programs():
    book = BOOK.replace("    var p: ?*Cell\n", "    var p: ?*Cell\n    var p2: ?*Cell\n").replace(
        "        self.p = null\n        self.n = n\n", "        self.p = null\n        self.p2 = null\n        self.n = n\n", 1)
    keeps = book.replace("    var p2: ?*Cell\n", "    var p2: ?*Cell\n    var aux: Held\n").replace(
        "        self.p2 = null\n", "        self.p2 = null\n        self.aux = Keeper(null)\n", 1)
    listed = book.replace("    var p2: ?*Cell\n", "    var p2: ?*Cell\n    var ps: [?*Cell]\n").replace(
        "        self.p2 = null\n", "        self.p2 = null\n        self.ps = [null]\n", 1)
    for name, (method, lines, stale) in OWN.items():
        body = "\n    ".join(lines)
        one = (keeps if "aux" in method else listed if "ps" in method else book).rstrip()[:-1] + "    " + method.replace("\n", "\n    ") + "\n}\n"
        yield f"own / {name}", stale, f"{HEADER}{one}{OWN_TOP}\nfunc main() {{\n    var b = Book(2)\n    {M}\n    {body}\n}}\n"
    for name, (lines, stale) in PAIRS.items():
        body = "\n    ".join(lines)
        yield f"pair / {name}", stale, f"{HEADER}{PAIR}\nfunc main() {{\n    var d = Pair()\n    {body}\n}}\n"


# A list of such pointers: (use, stale).
LISTS = """
object Many {
    var sh: Shape
    var ps: [*Cell]
    init() {
        self.sh = mk(2)
        self.ps = []
    }
    func mark() { self.ps.push(self.sh.cell()) }
    func turn(n: Int) { self.sh = mk(n) }
    func size() -> Int { return self.ps.len() }
    func clear() { self.ps.clear() }
    func empty() { self.ps = [] }
    func sum() -> Int {
        var t = 0
        for q in self.ps { t += q.v }
        return t
    }
    func during(k: Int) -> Int {
        var t = 0
        for q in self.ps {
            self.sh = mk(k)
            t += q.v
        }
        return t
    }
    func first(k: Int) -> Int {
        val l = self.ps[0]
        self.turn(k)
        return l.v
    }
}
"""
LIST = {
    "summed": (["m.mark()", "m.turn(5)", "println(\"{m.sum()}\")"], True),
    "sized": (["m.mark()", "m.turn(5)", "println(\"{m.size()}\")"], False),
    "emptied by another list": (["m.mark()", "m.turn(5)", "m.empty()", "println(\"{m.sum()}\")"], False),
    "cleared": (["m.mark()", "m.turn(5)", "m.clear()", "println(\"{m.sum()}\")"], False),
    "summed before": (["m.mark()", "println(\"{m.sum()}\")", "m.turn(5)"], False),
    "replaced in the loop": (["m.ps.push(m.sh.cell())", "println(\"{m.during(5)}\")"], True),
    "replaced after a read": (["m.ps.push(m.sh.cell())", "println(\"{m.first(5)}\")"], True),
}


def list_programs():
    for name, (lines, stale) in LIST.items():
        body = "\n    ".join(lines)
        yield f"list / {name}", stale, f"{HEADER}{LISTS}\nfunc main() {{\n    var m = Many()\n    {body}\n}}\n"


# What a lambda called where it is written returns is followed once #4122 is
# done: until then accepted, and counted with the known ones either way.
EITHER = {f"a lambda / {c}" for c in ("field assigned", "object assigned", "by a method", "by a function", "in a branch")}
KNOWN = {
    # Only a local, or a parameter, has a row for each of its fields.
    **{f"kept / {c}": "#4195" for c in ("in a list", "in a field", "shared", "nine fields")},
}
STOPPED = ("getter", "two functions", "one of two", "a lambda", "getter of a global", "element", "of a field",
           "nested", "nested in a variable", "shared getter", "object", "kept", "own", "list")


def run(cmd, cwd):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)


def cell(ironc, tmp, k, name, stale, source):
    path = os.path.join(tmp, f"p{k}.iron")
    exe = os.path.join(tmp, f"p{k}")
    with open(path, "w") as f:
        f.write(source)
    built = run([ironc, "build", "--borrow-check=off", path, "-o", exe], tmp)
    if built.returncode != 0:
        return name, "does not build: " + (built.stdout + built.stderr)[:600]
    ran = run([exe], tmp)
    stopped = ran.returncode != 0
    if stopped and "stale pointer dereference" not in ran.stdout + ran.stderr:
        return name, f"ended with {ran.returncode}: {ran.stderr[:300]}"
    if stale and not stopped:
        return name, "the cell says the pointer is stale, and the program runs to its end"
    if stopped and not stale and name.split(" / ")[0] not in STOPPED:
        return name, "stopped at run time, and the pointer is good"
    os.remove(exe)
    for mode in ("on", "strict"):
        got = run([ironc, "check", f"--borrow-check={mode}", path], tmp)
        text = got.stdout + got.stderr
        rejected = got.returncode != 0
        if rejected and "E0376" not in text:
            return name, f"{mode}: rejected for another reason: {text[:400]}"
        if rejected != stale:
            what = "accepted, and the pointer is stale" if stale else "rejected, and the pointer is good"
            return name, f"{mode}: {what}\n{text[:700]}"
    return name, "stale" if stale else "stopped" if stopped else "good"


def main():
    ironc = os.path.abspath(sys.argv[1])
    part = sys.argv[2] if len(sys.argv) > 2 else ""
    programs = [p for table in (object_programs, root_programs, order_programs, kept_programs, own_programs, list_programs) for p in table() if part in p[0]]
    bad = 0
    known = sum(1 for p in programs if p[0] in KNOWN)
    count = {"stale": 0, "good": 0, "stopped": 0}
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(
            int(os.environ.get("IRON_TEST_JOBS", "4"))) as pool:
        jobs = [pool.submit(cell, ironc, tmp, k, *p) for k, p in enumerate(programs)]
        for job in jobs:
            name, verdict = job.result()
            right = verdict in count
            if right:
                count[verdict] += 1
            if name in EITHER and (right or verdict.endswith("the pointer is stale\n")):
                known += not right
            elif right == (name in KNOWN):
                bad += 1
                print(f"FAIL {name}: {'right now, take it out of KNOWN' if right else verdict}")
    print(f"{len(programs)} programs: {count['stale']} stale and rejected, {count['good']} good and accepted, "
          f"{count['stopped']} good, accepted and stopped at run time (#2125), "
          f"{known} known, {bad} wrong")
    return 1 if bad or not programs else 0


if __name__ == "__main__":
    sys.exit(main())
