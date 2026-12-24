#!/usr/bin/env python3
"""An interface value lent by value is not changed where it is kept while
the call reads its copy, when it owns a list, a map, a set or a Box (#2384).

A call that is given an interface value by value reads a copy of its bytes.
A list, a map, a set and a Box the value owns are not copied (a list is
never copied implicitly): they are pinned. So after a method changed the
value where it is kept, the callee read the plain fields as they were at
the call and the contents of the list as they are now: `73` for a value
that was `6` at the call and is `173` now. The program now stops before
the statement of the method that writes inside the list, with
`iron: a value that is in use was changed` (iron_lent_list_changed_panic).

This writes one program for every combination that makes sense of

  size    the implementor lies in the interface value (small), or behind a
          pointer (large): the call is given a copy of the cell (#2088)
  owns    what the implementor owns: a list of numbers, a list of lists
          (an inner list replaced, or added to), a list of Strings, a map,
          a set, a Box, an object held by value that owns a list (the
          method of the implementor calls a method of the part), a list
          in an array of fixed size, in an optional; and
          nothing but numbers (plain), or a String beside them (text)
  place   where the value is kept: a global, a local, a field of an
          object, an element of a list of interface values, the variable
          of a `for` loop over such a list, an element of an array of
          fixed size, a field of an object that is an element of a list
  route   how the change is reached while the call runs: a function value
          the call is given, a function the callee calls by name, a later
          argument of the same call, a function that takes the value as a
          `var` parameter
  change  a method that writes the list and a number, a method that writes
          a number only, a method that does not change its receiver, the
          whole value assigned, and a change made before the call

and, for a global and an element of a list, one program for each way a
method reaches the write or only reads (WAYS: a number of the list given
to a `var` parameter, the list given to one, a branch, a loop, a part;
`len`, `sum`, `contains`, `get`, `copy`, a function that takes the list
by value, an optional that is read, a function value in a field, a branch
that is not taken), and for a method that starts the lend itself
(SELF_LENDS: `with_number(g, poke(self))` in a method of `g`),

and holds each program to this. Each prints what a direct read gives just
before the call, then what the callee read.

  - the implementor owns a list, a map or a set, and a method that writes
    inside it runs on the value under the call (`change`, also reached
    through `bump`, through a method of the part that owns the list,
    through an element of an array of fixed size): the program stops with
    the message above, having printed nothing of the callee (must_stop);
  - every other program runs to its end, and the callee read what the
    direct read gave before the call: the value as it was at the call,
    never a mix (must_run). Among them a method that only replaces a part
    of its receiver, which is not asked: a number (`number`, and
    `bump_number`, which calls it), a String (`text`);
  - a method that replaces the Box of its receiver is not asked either,
    and stops at the pin of the cell, as before (must_pin).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--valgrind] [--release] [--report FILE]

--stride N takes every Nth program. --valgrind runs each program under
valgrind and fails on a memory error. --report writes one line per
program: its name and what the run did.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

MESSAGE = "iron: a value that is in use was changed"
PIN_MESSAGE = "iron: list changed while a pointer to one of its elements is in use"

# owns: (declarations before the implementor, field declarations, statements
# of init, the read, the write of the method that changes the contents)
OWNS = {
    "ints": ("", "var xs: [Int]", "self.xs = [r, r + 1, r + 2]", "self.xs[0]", "self.xs[0] = 70"),
    "rows": ("", "var rows: [[Int]]", "self.rows = [[r, r + 1, r + 2]]", "self.rows[0][0]",
             "self.rows[0] = [70, 71, 72, 73, 74, 75, 76, 77, 78]"),
    "rowset": ("", "var rows: [[Int]]", "self.rows = [[r, r + 1, r + 2]]", "self.rows[0][0]",
               "self.rows[0][0] = 70"),
    "rowpush": ("", "var rows: [[Int]]", "self.rows = [[r, r + 1, r + 2]]", "self.rows[0].len()",
                "self.rows[0].push(9)"),
    "names": ("", "var names: [String]", 'self.names = ["abc"]', "self.names[0].len()",
              'self.names[0] = "a longer name than the first one was"'),
    "map": ("", "var m: Map[Int, Int]", "self.m = Map[Int, Int]()\n        self.m.put(0, r)",
            "self.m.get(0)", "self.m.put(0, 70)"),
    "set": ("", "var seen: Set[Int]", "self.seen = Set[Int]()\n        self.seen.add(r)",
            "self.seen.len() + 2", "self.seen.add(70)"),
    "box": ("object Wax {\n    var a: Int\n    init(a: Int) { self.a = a }\n}\n",
            "var b: Box[Wax]", "self.b = Box[Wax](Wax(r))", "self.b.unwrap().a",
            "self.b = Box[Wax](Wax(70))"),
    "part": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n"
             "    func set() { self.xs[0] = 70 }\n}\n",
             "var p: Part", "self.p = Part(r)", "self.p.xs[0]", "self.p.set()"),
    "array": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n"
              "    func set() { self.xs[0] = 70 }\n}\n",
              "var ps: [Part; 2]", "self.ps = [Part(r), Part(r)]", "self.ps[1].xs[0]", "self.ps[1].set()"),
    "optional": ("", "var xs: [Int]?", "self.xs = [r, r + 1, r + 2]", "self.first()", "self.put()"),
    "plain": ("", "var k: Int", "self.k = r", "self.k", "self.k = 70"),
    "text": ("", "var name: String", 'self.name = "abc"', "self.name.len()",
             'self.name = "a longer name than the first one was"'),
}
OWNERS = [o for o in OWNS if o not in ("plain", "text")]
OPTIONAL_METHODS = """    readonly func first() -> Int {
        if self.xs != null { return self.xs[0] }
        return 0
    }
    func put() {
        if self.xs != null { self.xs[0] = 70 }
    }
"""

SIZES = ["small", "large"]
PLACES = ["global", "local", "field", "element", "forvar", "array", "elemfield"]
ROUTES = ["lambda", "named", "later", "varparam"]
CHANGES = ["contents", "number", "readonly", "assign", "before"]

PAD = ["p%d" % i for i in range(1, 12)]


def implementor(size, owns):
    before, field, init, read, write = OWNS[owns]
    pads = PAD if size == "large" else []
    out = before
    out += "object Circle impl Shape {\n    var r: Int\n    %s\n" % field
    out += "".join("    var %s: Int\n" % p for p in pads)
    out += "    init(r: Int) {\n        self.r = r\n        %s\n" % init
    out += "".join("        self.%s = 0\n" % p for p in pads)
    out += "    }\n"
    if owns == "optional":
        out += OPTIONAL_METHODS
    out += "    readonly func total() -> Int { return %s + self.r }\n" % read
    out += "    func change() {\n        self.r += 100\n        %s\n    }\n" % write
    out += "    func number() { self.r += 100 }\n"
    out += "    func bump() -> Int {\n        self.change()\n        return 0\n    }\n"
    out += "    func bump_number() -> Int {\n        self.number()\n        return 0\n    }\n"
    out += "}\n"
    return out


HEAD = """interface Shape {
    readonly func total() -> Int
    func change()
    func number()
    func bump() -> Int
    func bump_number() -> Int
}
"""
DOT = """object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
    func change() {}
    func number() {}
    func bump() -> Int { return 0 }
    func bump_number() -> Int { return 0 }
}
object Holder {
    var s: Shape
    init() { self.s = Circle(3) }
}
"""


def program(size, owns, place, route, change):
    """The text of one program, or None for a combination that cannot be
    written."""
    # Where the value is kept, and how the code under the call names it.
    globals_, locals_ = "", ""
    if place == "global":
        globals_ = "var g: Shape = Circle(3)\n"
        lent = target = "g"
    elif place == "local":
        locals_ = "    var l: Shape = Circle(3)\n"
        lent = target = "l"
    elif place == "field":
        globals_ = "var h = Holder()\n"
        lent = target = "h.s"
    elif place == "element":
        globals_ = "var xs: [Shape] = [Circle(3), Dot(4)]\n"
        lent = target = "xs[0]"
    elif place == "forvar":
        globals_ = "var xs: [Shape] = [Circle(3)]\n"
        lent, target = "x", "xs[0]"
    elif place == "array":
        globals_ = "var arr: [Shape; 2] = [Circle(3), Dot(4)]\n"
        lent = target = "arr[0]"
    elif place == "elemfield":
        globals_ = "var hs: [Holder] = [Holder(), Holder()]\n"
        lent = target = "hs[1].s"
    else:
        raise ValueError(place)
    is_global = place != "local"
    if route == "named" and not is_global:
        return None
    if change == "before" and route != "lambda":
        return None
    if change == "assign" and route == "later":
        return None

    # What runs under the call.
    if change == "contents":
        act, later = "%s.change()" % target, "%s.bump()" % target
    elif change == "number":
        act, later = "%s.number()" % target, "%s.bump_number()" % target
    elif change == "readonly":
        act, later = "sink(%s.total())" % target, "%s.total() * 0" % target
    elif change == "assign":
        act, later = "%s = Circle(9)" % target, None
    else:
        act, later = "", None
    if route == "varparam":
        if change == "contents":
            act = "mutate(%s)" % target
        elif change == "number":
            act = "mutate_number(%s)" % target
        elif change == "readonly":
            act = "sink(peek(%s))" % target
        elif change == "assign":
            act = "replace(%s)" % target

    funcs = """func sink(n: Int) {}
func mutate(var s: Shape) { s.change() }
func mutate_number(var s: Shape) { s.number() }
func peek(var s: Shape) -> Int { return s.total() }
func replace(var s: Shape) { s = Circle(9) }
func through(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.total()
}
func with_number(s: Shape, n: Int) -> Int { return s.total() + n }
"""
    if route == "named":
        funcs += "func act() { %s }\nfunc by_name(s: Shape) -> Int {\n    act()\n    return s.total()\n}\n" % act
        call = "by_name(%s)" % lent
    elif route == "later":
        call = "with_number(%s, %s)" % (lent, later)
    else:
        call = "through(%s, func() { %s })" % (lent, act)

    body = locals_
    if change == "before":
        body += "    %s.change()\n" % target
    if place == "forvar":
        body += "    for x in xs {\n"
        body += '        println("direct {x.total()}")\n'
        body += '        println("callee {%s}")\n' % call
        body += "    }\n"
    else:
        body += '    println("direct {%s.total()}")\n' % lent
        body += '    println("callee {%s}")\n' % call
    body += '    println("end")\n'
    return (HEAD + implementor(size, owns) + DOT + globals_ + funcs +
            "func main() {\n" + body + "}\n")


def expectation(owns, route, change):
    # `change()` of an implementor with a Box replaces the Box: no method
    # writes inside the cell, and the pin of the cell stops the
    # replacement, as it did before.
    if owns == "box" and change == "contents":
        return "pin"
    if owns in OWNERS and change == "contents":
        return "stop"
    return "run"


# How a method reaches the write, or only reads: (statements of `tally()`,
# what the program does). The implementor owns a list, a map, an optional
# list, a function value and an object that owns a list.
WAYS = {
    # A write inside a list, a map, a set of the receiver: the program stops.
    "var_number": ("incr(self.xs[0])", "stop"),
    "var_list": ("refill(self.xs)", "stop"),
    "push": ("self.xs.push(70)", "stop"),
    "branch_taken": ("if self.r > 0 { self.xs[0] = 70 }", "stop"),
    "loop": ("var i = 0\n        while i < 3 {\n            self.xs[i] = 70\n            i += 1\n        }", "stop"),
    "map_put": ("self.m.put(0, 70)", "stop"),
    "optional_set": ("if self.o != null { self.o[0] = 70 }", "stop"),
    "part_list": ("self.p.ys[0] = 70", "stop"),
    "part_method": ("self.p.fill()", "stop"),
    # A read of one, beside a number that is replaced: the program runs.
    "len_index": ("self.r += self.xs.len() + self.xs[1]", "run"),
    "sum": ("self.r += self.xs.sum()", "run"),
    "contains": ("if self.xs.contains(3) { self.r += 100 }", "run"),
    "get": ("self.r += self.xs.get(1)", "run"),
    "copy": ("val c = self.xs.copy()\n        self.r += c.len()", "run"),
    "sorted_copy": ("var c = self.xs.copy()\n        c.sort()\n        self.r += c[0]", "run"),
    "slice": ("self.r += self.xs[0..2].len()", "run"),
    "map_get": ("self.r += self.m.get(0)", "run"),
    "by_value_function": ("self.r += count(self.xs)", "run"),
    "self_by_value": ("self.r += with_number(self, 0)", "run"),
    "optional_read": ("if self.o != null { self.r += self.o.len() }", "run"),
    "function_field": ("self.f()\n        self.r += 100", "run"),
    "branch_not_taken": ("if self.r > 1000 { self.xs[0] = 70 }\n        self.r += 100", "run"),
    "for_read": ("for x in self.xs { self.r += x }", "run"),
    "part_number": ("self.p.k = 70\n        self.r += 100", "run"),
    "optional_part_number": ("if self.op != null { self.op.k = 70 }\n        self.r += 100", "run"),
    "optional_part_list": ("if self.op != null { self.op.ys[0] = 70 }", "stop"),
    "map_find": ("val q = self.m.find(0)\n        self.r += 100", "run"),
    "map_copy": ("val c = self.m.copy()\n        self.r += c.len()", "run"),
    # The cell of a `Box` is reached through a value that cannot itself be
    # changed: `unwrap()` hands out a pointer to it.
    "box_read": ("self.r += self.b.unwrap().k", "run", "box"),
    "box_is_null": ("if self.b.is_null() { self.r += 1 }\n        self.r += 100", "run", "box"),
    "box_self_by_value": ("self.r += with_number(self, 0)", "run", "box"),
    "box_cell_number": ("self.b.unwrap().k = 70", "stop", "box"),
    "box_cell_list": ("self.b.unwrap().ys[0] = 70", "stop", "box"),
    "box_readonly_method": ("self.sneak()", "stop", "box"),
    "box_list_by_value": ("write_boxes(self.bs)", "stop", "box"),
    "box_list_by_value_read": ("self.r += read_boxes(self.bs)", "run", "box"),
    "box_pointer_by_value": ("write_cell(self.b.unwrap())", "stop", "box"),
    "box_recursive_reader": ("self.r += depth(self, 2)", "run", "box"),
    "part_pointer_of": ("poke_part(self.p)", "stop"),
    # An object of numbers: a copy of it shares nothing, but written where
    # a list keeps it, it is a write inside the list.
    "plain_copy_into_field": ("self.pt = self.pts[0]\n        self.r += 100", "run"),
    "plain_copy_changed": ("var q = self.pts[0]\n        q.a = 5\n        self.r += q.a", "run"),
    "plain_copy_by_helper": ("self.pt = moved(self.pts[0])\n        self.r += 100", "run"),
    "plain_in_list_literal": ("val l = [self.pt, self.pt]\n        self.r += l.len()", "run"),
    "plain_element_written": ("self.pts[0].a = 70", "stop"),
    "plain_element_to_var": ("incr(self.pts[0].a)", "stop"),
    "stage_own_list": ("self.r += self.xs.map(func(x: Int) -> Int { return x * 2 }).len()", "run"),
    "stage_in_helper": ("self.r += doubled(self.xs)", "run"),
}
# A method that starts the lend itself: the value it lives in is given to
# a call whose later argument, or whose loop, changes the receiver.
SELF_LENDS = {
    "later": ("return with_number(%s, poke(self))", ""),
    "method": ("return with_number(%s, self.both())", ""),
    "loop": ("var t = 0\n        for x in shapes { t = with_number(x, poke(self)) }\n        return t", "element"),
}
WAY_PLACES = ["global", "element"]


def way_program(size, way, place, self_lend):
    pads = PAD if size == "large" else []
    out = """interface Shape {
    readonly func total() -> Int
    func tally()
    func tricky() -> Int
}
object Part {
    var k: Int
    var ys: [Int]
    init(r: Int) {
        self.k = r
        self.ys = [r]
    }
    func fill() { self.ys[0] = 70 }
}
object Pt {
    var a: Int
    init(a: Int) { self.a = a }
}
object Circle impl Shape {
    var r: Int
    var xs: [Int]
    var m: Map[Int, Int]
    var o: [Int]?
    var f: func() -> Void
    var p: Part
    var op: Part?
    var pt: Pt
    var pts: [Pt]
"""
    boxed = not self_lend and len(WAYS[way]) > 2
    if boxed:
        out += "    var b: Box[Part]\n    var bs: [Box[Part]]\n"
    out += "".join("    var %s: Int\n" % q for q in pads)
    out += """    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1, r + 2]
        self.m = Map[Int, Int]()
        self.m.put(0, r)
        self.o = [1, 2]
        self.f = nothing
        self.p = Part(r)
        self.op = Part(r)
        self.pt = Pt(r)
        self.pts = [Pt(r), Pt(r + 1)]
"""
    if boxed:
        out += "        self.b = Box[Part](Part(r))\n        self.bs = [Box[Part](Part(r))]\n"
    out += "".join("        self.%s = 0\n" % q for q in pads)
    out += "    }\n"
    out += "    readonly func total() -> Int { return self.xs[0] + self.r }\n"
    target = "g" if place == "global" else "shapes[0]"
    if self_lend:
        out += "    func tally() {}\n"
        out += "    func both() -> Int {\n        self.r += 100\n        self.xs[0] = 70\n        return 0\n    }\n"
        body = SELF_LENDS[way][0]
        out += "    func tricky() -> Int {\n        %s\n    }\n" % (body % target if "%s" in body else body)
    else:
        if boxed:
            out += "    readonly func sneak() { self.b.unwrap().ys[0] = 70 }\n"
        out += "    func tally() {\n        %s\n    }\n" % WAYS[way][0]
        out += "    func tricky() -> Int { return 0 }\n"
    out += """}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
    func tally() {}
    func tricky() -> Int { return 0 }
}
func nothing() {}
func incr(var n: Int) { n = 70 }
func refill(var l: [Int]) { l[0] = 70 }
func count(l: [Int]) -> Int { return l.len() }
func poke(var c: Circle) -> Int {
    c.r += 100
    c.xs[0] = 70
    return 0
}
func through(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.total()
}
func with_number(s: Shape, n: Int) -> Int { return s.total() + n }
func write_boxes(bs: [Box[Part]]) { bs[0].unwrap().ys[0] = 70 }
func read_boxes(bs: [Box[Part]]) -> Int { return bs[0].unwrap().k }
func moved(p: Pt) -> Pt { return Pt(p.a + 1) }
func doubled(xs: [Int]) -> Int { return xs.map(func(x: Int) -> Int { return x * 2 }).len() }
func write_cell(q: *unchecked Part) { q.ys[0] = 70 }
func poke_part(p: Part) {
    val q = Ptr.of(p)
    q.ys[0] = 70
}
"""
    if boxed:
        out += """func depth(c: Circle, n: Int) -> Int {
    if n == 0 { return c.b.unwrap().k }
    return depth(c, n - 1)
}
"""
    out += "var g: Shape = Circle(3)\n" if place == "global" else "var shapes: [Shape] = [Circle(3), Dot(4)]\n"
    out += 'func main() {\n    println("direct {%s.total()}")\n' % target
    if self_lend:
        out += '    println("callee {%s.tricky()}")\n' % target
    else:
        out += '    println("callee {through(%s, func() { %s.tally() })}")\n' % (target, target)
    out += '    println("end")\n}\n'
    return out


# What the stop does not reach yet: each program reads the mix (`73`) in a
# default build. A cell that stops, or reads the value as it was, fails
# here so that it is moved to the cells above when its issue is closed.
GAP_BASE = """interface Shape {
    readonly func total() -> Int
    func change()
    func tricky() -> Int
}
object Circle impl Shape {
    var r: Int
    var xs: [Int]
%s    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1, r + 2]
%s    }
    readonly func total() -> Int { return self.xs[0] + self.r }
    func change() {
        self.r += 100
        self.xs[0] = 70
    }
    func tricky() -> Int { return helper(self.xs) }
}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
    func change() {}
    func tricky() -> Int { return 0 }
}
object Holder {
    var s: Shape
    init() { self.s = Circle(3) }
    readonly func lend(f: func() -> Void) -> Int { return through(self.s, f) }
}
object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1, r + 2]
    }
    readonly func total() -> Int { return self.xs[0] + self.r }
    func change() {
        self.r += 100
        self.xs[0] = 70
    }
}
var d0: Shape = Dot(1)
var g: Shape = Circle(3)
func through(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.total()
}
func helper(var l: [Int]) -> Int { return through(g, func() { l[0] = 70 }) }
"""
# name: (issue, size, declarations, statements of main that print the direct
# read and what the callee read)
GAPS = {
    "plain_object": (2876, "small", """var w = Wide(3)
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
""", """    println("direct {w.total()}")
    println("callee {read(w, func() { w.change() })}")
"""),
    "handed_out_before": (2876, "small", "", """    println("direct {g.total()}")
    println("callee {g.tricky()}")
"""),
    "readonly_receiver": (2876, "small", "var h = Holder()\n", """    println("direct {h.s.total()}")
    println("callee {h.lend(func() { h.s.change() })}")
"""),
    "object_parameter": (2876, "small", """var h = Holder()
func via(v: Holder, f: func() -> Void) -> Int { return through(v.s, f) }
""", """    println("direct {h.s.total()}")
    println("callee {via(h, func() { h.s.change() })}")
"""),
    "array_parameter": (2876, "small", """var arr: [Shape; 2] = [Circle(3), Dot(4)]
func rda(v: [Shape; 2], f: func() -> Void) -> Int {
    f()
    return v[0].total()
}
""", """    println("direct {arr[0].total()}")
    println("callee {rda(arr, func() { arr[0].change() })}")
"""),
    "stage_array_large": (2876, "large", "var arr: [Shape; 2] = [Circle(3), Dot(4)]\n", """    println("direct {arr[0].total()}")
    var k = 0
    arr.forEach(func(s: Shape) {
        if k == 0 {
            arr[0].change()
            println("callee {s.total()}")
        }
        k += 1
    })
"""),
    # A place that `is` narrowed to the implementor is assigned by name,
    # outside every method of the implementor: a field of the receiver of
    # another object's method, and a local given to a `var` parameter by a
    # later argument of the call that reads it.
    "narrowed_field": (2876, "small", """object World {
    var shape: Shape
    init() { self.shape = Circle(3) }
    func poke() {
        if self.shape is Circle {
            self.shape.r += 100
            self.shape.xs[0] = 70
        }
    }
}
var w = World()
""", """    println("direct {w.shape.total()}")
    println("callee {through(w.shape, func() { w.poke() })}")
"""),
    "narrowed_field_large": (2876, "large", """object World {
    var shape: Shape
    init() { self.shape = Circle(3) }
    func poke() {
        if self.shape is Circle {
            self.shape.r += 100
            self.shape.xs[0] = 70
        }
    }
}
var w = World()
""", """    println("direct {w.shape.total()}")
    println("callee {through(w.shape, func() { w.poke() })}")
"""),
    "narrowed_local_var_parameter": (2876, "small", """func two(s: Shape, n: Int) -> Int { return s.total() }
func poke(var c: Circle) -> Int {
    c.r += 100
    c.xs[0] = 70
    return 0
}
""", """    var s: Shape = Circle(3)
    println("direct {s.total()}")
    if s is Circle {
        println("callee {two(s, poke(s))}")
    }
"""),
    "for_array": (2398, "small", "var arr: [Shape; 2] = [Circle(3), Dot(4)]\n", """    var k = 0
    for x in arr {
        if k == 0 {
            println("direct {x.total()}")
            val got = through(x, func() { arr[0].change() })
            println("callee {got}")
        }
        k += 1
    }
"""),
    "for_bounded_vector": (2398, "small", "var bv: [Shape; <=4] = []\n", """    bv.push(Circle(3))
    var k = 0
    for x in bv {
        if k == 0 {
            println("direct {x.total()}")
            val got = through(x, func() { bv[0].change() })
            println("callee {got}")
        }
        k += 1
    }
"""),
    "map_get": (1832, "small", "var m: Map[Int, Shape] = Map[Int, Shape]()\n", """    m.put(0, Circle(3))
    println("direct {m.get(0).total()}")
    println("callee {through(m.get(0), func() { m.get(0).change() })}")
"""),
    "concrete_converted": (2572, "small", "var c = Circle(3)\n", """    println("direct {c.total()}")
    println("callee {through(c, func() { c.change() })}")
"""),
}


# Two more, each a program of its own (the cell of a `Box`): a function
# value that captured a pointer to the cell before the value was lent, and
# a readonly method that writes the cell through `unwrap()`, called
# directly under the call.
GAP_PROGRAMS = {
    "closure_holds_box_pointer": (2876, """object Part {
    var k: Int
    var xs: [Int]
    init(r: Int) {
        self.k = r
        self.xs = [r, r + 1, r + 2]
    }
    func set() { self.xs[0] = 70 }
    func num() { self.k = 70 }
    func maybe(b: Bool) { if b { self.xs[0] = 70 } }
    readonly func first() -> Int { return self.xs[0] }
}
interface Shape {
    readonly func total() -> Int
    func setup()
    func change()
}
object Circle impl Shape {
    var r: Int
    var b: Box[Part]
    var f: func() -> Void
    init(r: Int) {
        self.r = r
        self.b = Box[Part](Part(r))
        self.f = func() { sink(0) }
    }
    readonly func total() -> Int { return self.b.unwrap().xs[0] + self.r }
    func setup() {
        val q = self.b.unwrap()
        self.f = func() { q.xs[0] = 70 }
    }
    func change() {
        self.r += 100
        self.f()
    }
}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
    func setup() {}
    func change() {}
}
var g: Shape = Circle(3)
var d: Shape = Dot(1)
func sink(n: Int) {}
func through(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.total()
}
func main() {
    g.setup()
    println("direct {g.total()}")
    println("callee {through(g, func() { g.change() })}")
    println("end")
}
"""),
    "readonly_method_writes_box": (2876, """object Part {
    var k: Int
    var xs: [Int]
    init(r: Int) {
        self.k = r
        self.xs = [r, r + 1, r + 2]
    }
    func set() { self.xs[0] = 70 }
    func num() { self.k = 70 }
    func maybe(b: Bool) { if b { self.xs[0] = 70 } }
    readonly func first() -> Int { return self.xs[0] }
}
interface Shape {
    readonly func total() -> Int
    readonly func sneak()
}
object Circle impl Shape {
    var r: Int
    var b: Box[Part]
    init(r: Int) {
        self.r = r
        self.b = Box[Part](Part(r))
    }
    readonly func total() -> Int { return self.b.unwrap().xs[0] + self.b.unwrap().k + self.r }
    readonly func sneak() {
        self.b.unwrap().xs[0] = 70
    }
}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
    readonly func sneak() {}
}
var g: Shape = Circle(3)
var d: Shape = Dot(1)
func sink(n: Int) {}
func through(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.total()
}
func main() {
    println("direct {g.total()}")
    println("callee {through(g, func() { g.sneak() })}")
    println("end")
}
"""),
}


def gap_program(name):
    if name in GAP_PROGRAMS:
        return GAP_PROGRAMS[name][1]
    _, size, decls, body = GAPS[name]
    pads = PAD if size == "large" else []
    head = GAP_BASE % ("".join("    var %s: Int\n" % q for q in pads),
                       "".join("        self.%s = 0\n" % q for q in pads))
    return head + decls + "func main() {\n" + body + '    println("end")\n}\n'


def cells():
    for name in GAPS:
        yield "gap_%s_issue_%d" % (name, GAPS[name][0]), gap_program(name), "gap"
    for name in GAP_PROGRAMS:
        yield "gap_%s_issue_%d" % (name, GAP_PROGRAMS[name][0]), gap_program(name), "gap"
    for size in SIZES:
        for way in WAYS:
            for place in WAY_PLACES:
                yield ("way_%s_%s_%s" % (size, way, place), way_program(size, way, place, False),
                       WAYS[way][1])
        for way in SELF_LENDS:
            for place in WAY_PLACES:
                if SELF_LENDS[way][1] and SELF_LENDS[way][1] != place:
                    continue
                yield ("selflend_%s_%s_%s" % (size, way, place), way_program(size, way, place, True),
                       "stop")
    for size in SIZES:
        for owns in OWNS:
            for place in PLACES:
                for route in ROUTES:
                    for change in CHANGES:
                        text = program(size, owns, place, route, change)
                        if text is None:
                            continue
                        name = "_".join((size, owns, place, route, change))
                        yield name, text, expectation(owns, route, change)


def run_cell(ironc, work, cell, valgrind, release):
    name, text, want = cell
    src = os.path.join(work, name + ".iron")
    exe = os.path.join(work, name + ".bin")
    with open(src, "w") as f:
        f.write(text)
    cmd = [ironc, "build", name + ".iron", "-o", name + ".bin"] + (["--release"] if release else [])
    try:
        b = subprocess.run(cmd, cwd=work, capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return name, False, "build timed out"
    if b.returncode != 0:
        return name, False, "does not build:\n" + b.stdout + b.stderr
    run = ["valgrind", "-q", "--error-exitcode=77", exe] if valgrind else [exe]
    try:
        r = subprocess.run(run, capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return name, False, "run timed out"
    finally:
        pass
    out = r.stdout.splitlines()
    if valgrind and (r.returncode == 77 or "Invalid " in r.stderr):
        return name, False, "memory error:\n" + r.stderr
    if want == "gap":
        ok = (r.returncode == 0 and len(out) == 3 and out[0].startswith("direct ") and
              out[1].startswith("callee ") and out[1] != "callee " + out[0][len("direct "):] and
              out[2] == "end")
        what = "reads the mix (known gap)" if ok else (
            "is listed as a gap whose callee reads another value than the direct read, and did "
            "this (exit %d): if it now stops or reads the value as it was, move it out of GAPS "
            "and say so on its issue\n%s%s" % (r.returncode, r.stdout, r.stderr))
        return name, ok, what
    if want in ("stop", "pin"):
        ok = (r.returncode != 0 and (MESSAGE if want == "stop" else PIN_MESSAGE) in r.stderr and
              len(out) == 1 and
              out[0].startswith("direct "))
        what = "stops" if ok else "must stop with the message, and did this (exit %d):\n%s%s" % (
            r.returncode, r.stdout, r.stderr)
        return name, ok, what
    ok = (r.returncode == 0 and len(out) == 3 and out[0].startswith("direct ") and
          out[1] == "callee " + out[0][len("direct "):] and out[2] == "end")
    what = "runs, callee reads %s" % out[1][len("callee "):] if ok else (
        "must run and read the value as it was at the call, and did this (exit %d):\n%s%s" % (
            r.returncode, r.stdout, r.stderr))
    return name, ok, what


def main():
    args = sys.argv[1:]
    jobs, stride, only, report = 4, 1, None, None
    listing = valgrind = release = False
    pos = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "-j":
            jobs = int(args[i + 1]); i += 1
        elif a == "--stride":
            stride = int(args[i + 1]); i += 1
        elif a == "--only":
            only = args[i + 1]; i += 1
        elif a == "--report":
            report = args[i + 1]; i += 1
        elif a == "--list":
            listing = True
        elif a == "--valgrind":
            valgrind = True
        elif a == "--release":
            release = True
        else:
            pos.append(a)
        i += 1
    todo = [c for c in cells() if only is None or only in c[0]]
    # (The known gaps and the ways are few and are always run.)
    few = [c for c in todo if c[0].startswith(("gap_", "way_", "selflend_"))]
    todo = few + [c for c in todo if c not in few][::stride]
    if listing:
        for name, _, want in todo:
            print(name, want)
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: run_cell(ironc, work, c, valgrind, release), todo))
    bad = [r for r in results if not r[1]]
    if report:
        with open(report, "w") as f:
            for name, ok, what in results:
                f.write("%s %s %s\n" % (name, "ok" if ok else "FAIL", what.splitlines()[0]))
    for name, _, what in bad[:40]:
        print("FAIL %s: %s" % (name, what))
    stops = sum(1 for c in todo if c[2] == "stop")
    pins = sum(1 for c in todo if c[2] == "pin")
    gaps = sum(1 for c in todo if c[2] == "gap")
    print("%d programs: %d must stop, %d must stop at the pin, %d must run, %d known gaps; %d failed" % (
        len(todo), stops, pins, len(todo) - stops - pins - gaps, gaps, len(bad)))
    if not bad:
        print("lent_list_changed_matrix OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
