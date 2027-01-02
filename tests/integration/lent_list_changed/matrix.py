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

  - the implementor owns a list, and a method that writes inside it runs on the value under the call (`change`, also reached
    through `bump`, through a method of the part that owns the list,
    through an element of an array of fixed size): the program stops with
    the message above, having printed nothing of the callee (must_stop);
  - every other program runs to its end, and the callee read what the
    direct read gave before the call: the value as it was at the call,
    never a mix (must_run). Among them a method that only replaces a part
    of its receiver, which is not asked: a number (`number`, and
    `bump_number`, which calls it), a String (`text`);
  - a method that replaces the Box of its receiver, or puts into its map or
    its set, stops at the pin of the cell or of the table (must_pin).

The same mix was reached where no such method is asked (#2876): an object
of a concrete type given by value, whose fields are assigned by name
anywhere, a list handed to a `var` parameter, a view, a method of an
element, a copy of where the value is kept. The keep of the call now
records the elements of each list the value owns and the cell of each
Box, and every statement that writes into such memory asks. The second
group (`object_`) writes one program for every combination of

  kind    what the object owns: a list of numbers, of lists, of objects,
          a list kept in columns, of Strings, an object that owns a list,
          an array of such objects (copied for the call: it runs), a Box,
          a list of objects that own a list, of `Box`es, of interface
          values, a map that lends its values (a `Box`, a list of them, a
          map of them, an object, an enum or a `nocopy` object that owns
          one, an interface value), such a map in an element or a `Box`
          (the cells of a map are named `table_`)
  place   a global, an element of a list, a field of an object
  way     OBJECT_WAYS (the fields assigned by name, a method, the object
          or the list given to a `var` parameter, also before the call
          started, a later argument, a callee called by name, a copy
          handed on, a `readonly` receiver; and what must run: a number
          of the object written, a read, another object, a local list,
          a change after or before the call) and, for one kind each,
          OBJECT_ONLY (sort, reverse, a view written or filled, `+=`, a
          method of an element, an element or an inner list replaced,
          added to or sorted, `len`, `contains`)

one program for each way a task reaches the write and is waited for, by an
`await`, the end of its pool or a message on a channel, started under the
call or before it (`task_`, TASK_WAYS), for a list, a `Box` and a value of
a map: it stops where the call goes on after the write, and runs where the
write is made before the call or is waited for after it; what a lock guards (`lock_`) is shared and stops
nothing;

one program for each value that is given where a lock or an atomic orders
the write (`order_`, #3098): 28 kinds of value (ORDER_KINDS) by the way it is
given (ORDER_GIVEN: held by an object, by an element, alone, by a small and
a large implementor in a list and in a variable), and what orders the two
(ORDER_WAYS: a Mutex, an RWLock, an atomic, one of them in a function that
is called, in a function value, behind an interface, in a `drop` block, or
in the task that is waited for) for four kinds, in the callee and in a later
operand: every one runs and reads the value as it was at the call;

and the cells that #2384 left as known gaps (CLOSED, `around_`) must stop.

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

from ordered_programs import PROGRAMS as ORDER_PROGRAMS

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
    # replacement, as it did before. So does the pin of a map or a set
    # whatever is put into it.
    if owns in ("box", "map", "set") and change == "contents":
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
    # (within the capacity: the call reads the count it was given)
    "push": ("self.xs.push(70)", "run"),
    "branch_taken": ("if self.r > 0 { self.xs[0] = 70 }", "stop"),
    "loop": ("var i = 0\n        while i < 3 {\n            self.xs[i] = 70\n            i += 1\n        }", "stop"),
    "map_put": ("self.m.put(0, 70)", "pin"),
    "optional_set": ("if self.o != null { self.o[0] = 70 }", "stop"),
    "part_list": ("self.p.ys[0] = 70", "stop"),
    "part_method": ("self.p.fill()", "stop"),
    "part_to_var": ("set_ys(self.p)", "stop"),
    # A part given to a `var` parameter that only replaces a number of it, and
    # a list of the method's own that a reading call made (#2878; writes.py
    # has the rest).
    "part_to_var_number": ("set_k(self.p)\n        self.r += 100", "run"),
    "mapped_changed": ("var c = self.xs.map(func(x: Int) -> Int { return x * 2 })\n        c[0] = 70\n"
                       "        self.r += c[0]", "run"),
    "slice_changed": ("var c = self.xs[0..2]\n        c[0] = 70\n        self.r += c[0]", "run"),
    "values_changed": ("var c = self.m.values()\n        c[0] = 70\n        self.r += c[0]", "run"),
    "part_copy_changed": ("var c = self.p.copy()\n        c.fill()\n        self.r += c.ys[0]", "run"),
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
func set_k(var p: Part) { p.k = 70 }
func set_ys(var p: Part) { p.ys[0] = 70 }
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
# unchecked build. A cell that stops, or reads the value as it was, fails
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
    "for_array": (2876, "small", "var arr: [Shape; 2] = [Circle(3), Dot(4)]\n", """    var k = 0
    for x in arr {
        if k == 0 {
            println("direct {x.total()}")
            val got = through(x, func() { arr[0].change() })
            println("callee {got}")
        }
        k += 1
    }
"""),
    "for_bounded_vector": (2876, "small", "var bv: [Shape; <=4] = []\n", """    bv.push(Circle(3))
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
    # The values of a table (#3029).
    "map_box_cell": (3029, """object Pt {
    var a: Int
    init(a: Int) { self.a = a }
}
object Wide {
    var r: Int
    var m: Map[Int, Box[Pt]]
    init(r: Int) {
        self.r = r
        self.m = Map[Int, Box[Pt]]()
        self.m.put(0, Box[Pt](Pt(r)))
    }
    readonly func total() -> Int { return self.m.get(0).unwrap().a * 10 + self.r }
}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
var w = Wide(3)
func main() {
    println("direct {w.total()}")
    val got = read(w, func() {
        w.r += 100
        w.m.get(0).unwrap().a = 70
    })
    println("callee {got}")
    println("end")
}
"""),
    "map_box_cell_in_element": (3029, """object Pt {
    var a: Int
    init(a: Int) { self.a = a }
}
object Row {
    var m: Map[Int, Box[Pt]]
    init(r: Int) {
        self.m = Map[Int, Box[Pt]]()
        self.m.put(0, Box[Pt](Pt(r)))
    }
}
object Wide {
    var r: Int
    var rows: [Row]
    init(r: Int) {
        self.r = r
        self.rows = [Row(r), Row(r + 1)]
    }
    readonly func total() -> Int { return self.rows[0].m.get(0).unwrap().a * 10 + self.r }
}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
var w = Wide(3)
func main() {
    println("direct {w.total()}")
    val got = read(w, func() {
        w.r += 100
        w.rows[0].m.get(0).unwrap().a = 70
    })
    println("callee {got}")
    println("end")
}
"""),
    # Lists fifteen deep, the number handed to a `var` parameter before
    # the call: the key of a type was cut at twelve levels and the number
    # was never listed (third probing round of #2876).
    "lists_nested_15_var_parameter": (2876, """object Wide {
    var r: Int
    var d: [[[[[[[[[[[[[[[Int]]]]]]]]]]]]]]]
    init(r: Int) {
        self.r = r
        self.d = [[[[[[[[[[[[[[[r, r + 1]]]]]]]]]]]]]]]
    }
    readonly func total() -> Int { return self.d[0][0][0][0][0][0][0][0][0][0][0][0][0][0][0] * 10 + self.r }
}
func sink(n: Int) {}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
var w = Wide(3)
func helper(var n: Int) -> Int {
    return read(w, func() {
        w.r += 100
        n = 70
    })
}
func main() {
    println("direct {w.total()}")
    val got = helper(w.d[0][0][0][0][0][0][0][0][0][0][0][0][0][0][0])
    println("callee {got}")
    println("end")
}
"""),
    # A list below seventeen objects nested by value was not owned at all
    # before #3034: no keep, no record.
    "chain_of_17_objects": (3034, """object O17 {
    var k: Int
    var o: [Int]
    init(r: Int) {
        self.k = r
        self.o = [r, r]
    }
}
object O16 {
    var k: Int
    var o: O17
    init(r: Int) {
        self.k = r
        self.o = O17(r)
    }
}
object O15 {
    var k: Int
    var o: O16
    init(r: Int) {
        self.k = r
        self.o = O16(r)
    }
}
object O14 {
    var k: Int
    var o: O15
    init(r: Int) {
        self.k = r
        self.o = O15(r)
    }
}
object O13 {
    var k: Int
    var o: O14
    init(r: Int) {
        self.k = r
        self.o = O14(r)
    }
}
object O12 {
    var k: Int
    var o: O13
    init(r: Int) {
        self.k = r
        self.o = O13(r)
    }
}
object O11 {
    var k: Int
    var o: O12
    init(r: Int) {
        self.k = r
        self.o = O12(r)
    }
}
object O10 {
    var k: Int
    var o: O11
    init(r: Int) {
        self.k = r
        self.o = O11(r)
    }
}
object O9 {
    var k: Int
    var o: O10
    init(r: Int) {
        self.k = r
        self.o = O10(r)
    }
}
object O8 {
    var k: Int
    var o: O9
    init(r: Int) {
        self.k = r
        self.o = O9(r)
    }
}
object O7 {
    var k: Int
    var o: O8
    init(r: Int) {
        self.k = r
        self.o = O8(r)
    }
}
object O6 {
    var k: Int
    var o: O7
    init(r: Int) {
        self.k = r
        self.o = O7(r)
    }
}
object O5 {
    var k: Int
    var o: O6
    init(r: Int) {
        self.k = r
        self.o = O6(r)
    }
}
object O4 {
    var k: Int
    var o: O5
    init(r: Int) {
        self.k = r
        self.o = O5(r)
    }
}
object O3 {
    var k: Int
    var o: O4
    init(r: Int) {
        self.k = r
        self.o = O4(r)
    }
}
object O2 {
    var k: Int
    var o: O3
    init(r: Int) {
        self.k = r
        self.o = O3(r)
    }
}
object O1 {
    var k: Int
    var o: O2
    init(r: Int) {
        self.k = r
        self.o = O2(r)
    }
}
func r17(x: O17) -> Int { return x.o[0] }
func s17(var x: O17) { x.o[0] = 70 }
func r16(x: O16) -> Int { return r17(x.o) }
func s16(var x: O16) { s17(x.o) }
func r15(x: O15) -> Int { return r16(x.o) }
func s15(var x: O15) { s16(x.o) }
func r14(x: O14) -> Int { return r15(x.o) }
func s14(var x: O14) { s15(x.o) }
func r13(x: O13) -> Int { return r14(x.o) }
func s13(var x: O13) { s14(x.o) }
func r12(x: O12) -> Int { return r13(x.o) }
func s12(var x: O12) { s13(x.o) }
func r11(x: O11) -> Int { return r12(x.o) }
func s11(var x: O11) { s12(x.o) }
func r10(x: O10) -> Int { return r11(x.o) }
func s10(var x: O10) { s11(x.o) }
func r9(x: O9) -> Int { return r10(x.o) }
func s9(var x: O9) { s10(x.o) }
func r8(x: O8) -> Int { return r9(x.o) }
func s8(var x: O8) { s9(x.o) }
func r7(x: O7) -> Int { return r8(x.o) }
func s7(var x: O7) { s8(x.o) }
func r6(x: O6) -> Int { return r7(x.o) }
func s6(var x: O6) { s7(x.o) }
func r5(x: O5) -> Int { return r6(x.o) }
func s5(var x: O5) { s6(x.o) }
func r4(x: O4) -> Int { return r5(x.o) }
func s4(var x: O4) { s5(x.o) }
func r3(x: O3) -> Int { return r4(x.o) }
func s3(var x: O3) { s4(x.o) }
func r2(x: O2) -> Int { return r3(x.o) }
func s2(var x: O2) { s3(x.o) }
func r1(x: O1) -> Int { return r2(x.o) }
func s1(var x: O1) { s2(x.o) }
object Wide {
    var r: Int
    var o: O1
    init(r: Int) {
        self.r = r
        self.o = O1(r)
    }
    readonly func total() -> Int { return r1(self.o) * 10 + self.r }
}
func sink(n: Int) {}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
var w = Wide(3)
func main() {
    println("direct {w.total()}")
    val got = read(w, func() {
        w.r += 100
        s1(w.o)
    })
    println("callee {got}")
    println("end")
}
"""),
}


# A map that lends its values below twenty objects nested by value, and one
# whose value is as deep: the walks of the keep go through a map (#3029)
# and to the end of a type (#3034). And a map in the variable of a loop over
# an array, which is recorded where the element lies (#3042).
def map_program(decls, wide_part, init, read, write, loop=False):
    return """object Pt {
    var a: Int
    init(a: Int) { self.a = a }
}
%sobject Wide {
    var r: Int
    %s
    init(r: Int) {
        self.r = r
        %s
    }
}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.%s * 10 + v.r
}
var ws: [Wide; 2] = [Wide(3), Wide(4)]
var w = Wide(3)
func main() {
    println("direct {read(w, func() {})}")
%s    println("end")
}
""" % (decls, wide_part, init, read, ("""    for x in ws {
        val got = read(x, func() {
            ws[0].r += 100
            ws[0].%s
        })
        println("callee {got}")
        break
    }
""" if loop else """    val got = read(w, func() {
        w.r += 100
        w.%s
    })
    println("callee {got}")
""") % write)


def nested_objects(first):
    return first + "".join("object C%d {\n    var c: C%d\n    init(r: Int) { self.c = C%d(r) }\n}\n" % (i, i - 1, i - 1)
                           for i in range(1, 21))


_MAP_INIT = "self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))"
GAP_PROGRAMS["map_below_20_objects"] = (3029, map_program(
    nested_objects("object C0 {\n    var m: Map[Int, Box[Pt]]\n    init(r: Int) {\n        %s\n    }\n}\n" % _MAP_INIT),
    "var c: C20", "self.c = C20(r)", "c" + ".c" * 20 + ".m.get(0).unwrap().a",
    "c" + ".c" * 20 + ".m.get(0).unwrap().a = 70"))
GAP_PROGRAMS["map_value_of_20_objects"] = (3029, map_program(
    nested_objects("object C0 {\n    var b: Box[Pt]\n    init(r: Int) { self.b = Box[Pt](Pt(r)) }\n}\n"),
    "var m: Map[Int, C20]", "self.m = Map[Int, C20]()\n        self.m.put(0, C20(r))",
    "m.get(0)" + ".c" * 20 + ".b.unwrap().a", "m.get(0)" + ".c" * 20 + ".b.unwrap().a = 70"))
GAP_PROGRAMS["map_in_array_loop_variable"] = (3029, map_program(
    "", "var m: Map[Int, Box[Pt]]", _MAP_INIT, "m.get(0).unwrap().a", "m.get(0).unwrap().a = 70", loop=True))


# The variable of a loop over an array of fixed size or a bounded vector, or a
# part of it, lent to a function of the program that writes the array itself:
# the copy the loop owns has the buffers of the array, and nothing was kept for
# the call (#3098). A list stopped.
def named_in_array_loop(array, part):
    return """object Wide {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r]
    }
}
object Outer {
    var n: Int
    var w: Wide
    init(r: Int) {
        self.n = r
        self.w = Wide(r)
    }
}
var ws: %s = [Outer(3), Outer(4)]
func write() {
    ws[0].w.r += 100
    ws[0].w.xs[0] = 70
}
func read(%s) -> Int {
    write()
    return %s.xs[0] * 10 + %s.r
}
func main() {
    println("direct 33")
    for x in ws {
        val got = read(%s)
        println("callee {got}")
        break
    }
    println("end")
}
""" % ((array,) + (("v: Wide", "v", "v", "x.w") if part else ("v: Outer", "v.w", "v.w", "x")))


for _array, _named in (("[Outer; 2]", "array"), ("[Outer; <=4]", "bounded_vector")):
    for _part in (False, True):
        GAP_PROGRAMS["named_in_%s_loop%s" % (_named, "_part" if _part else "")] = (
            3098, named_in_array_loop(_array, _part))

GAP_PROGRAMS["interface_in_array_loop"] = (3098, """interface Shape {
    readonly func total() -> Int
    func put()
}
object Dot impl Shape {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r]
    }
    readonly func total() -> Int { return self.xs[0] * 10 + self.r }
    func put() {
        self.r = 100
        self.xs[0] = 70
    }
}
var arr: [Shape; 2] = [Dot(3), Dot(4)]
func write() { arr[0].put() }
func read(v: Shape) -> Int {
    write()
    return v.total()
}
func main() {
    println("direct 33")
    for s in arr {
        val got = read(s)
        println("callee {got}")
        break
    }
    println("end")
}
""")
# The callee writes the cell itself, in a program where it takes a lock as
# well: the value is not copied, which would take the write with it (#3098).
GAP_PROGRAMS["cell_written_by_callee_with_a_lock"] = (3098, """object Account {
    var n: Int
    init(n: Int) { self.n = n }
}
object Desk {
    var r: Int
    var b: Box[Account]
    init() {
        self.r = 3
        self.b = Box[Account](Account(3))
    }
}
val m = Mutex[Int](0)
var d = Desk()
func read(v: Desk) -> Int {
    m.lock().set(1)
    v.b.unwrap().n += 67
    return v.b.unwrap().n * 10 + v.r
}
func main() {
    val t = spawn("other") { m.lock().set(2) }
    await t
    println("direct 33")
    val got = read(d)
    println("callee {got}")
    println("end")
}
""")


def gap_program(name):
    if name in GAP_PROGRAMS:
        return GAP_PROGRAMS[name][1]
    _, size, decls, body = GAPS[name]
    pads = PAD if size == "large" else []
    head = GAP_BASE % ("".join("    var %s: Int\n" % q for q in pads),
                       "".join("        self.%s = 0\n" % q for q in pads))
    return head + decls + "func main() {\n" + body + '    println("end")\n}\n'


# ── A plain object, and the ways round the methods (#2876) ─────────────────
# The stop of #2384 is asked by the methods of an interface value, by where
# its bytes lie. The same mix is reached where no such method is asked: an
# object of a concrete type given by value (its fields are assigned by
# name anywhere), a list handed to a `var` parameter, a view, a method of
# an element, a copy of where the value is kept. The keep of the call
# records the elements of each list the value owns and the cell of each
# `Box`, and the statement that writes there asks (IRON_LENT_WRITE_CHECK).
#
# kind: (declarations, field, init, read, the write through `@`, the
#        parameter type, argument and body of a `var` parameter that
#        reaches the write, or None)
MAP_SHAPES = ("interface Shape {\n    readonly func total() -> Int\n    func change()\n}\n"
              "object Big impl Shape {\n    var n: Int\n" +
              "".join("    var p%d: Int\n" % i for i in range(8)) +
              "    init(n: Int) {\n        self.n = n\n" +
              "".join("        self.p%d = 0\n" % i for i in range(8)) +
              "    }\n    readonly func total() -> Int { return self.n }\n"
              "    func change() { self.n = 70 }\n}\n"
              "object Row impl Shape {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r] }\n"
              "    readonly func total() -> Int { return self.xs[0] }\n"
              "    func change() { self.xs[0] = 70 }\n}\n"
              "var spare_big: Shape = Big(1)\nvar spare_row: Shape = Row(1)\n")
OBJECT_KINDS = {
    "ints": ("", "var xs: [Int]", "self.xs = [r, r + 1, r + 2]", "self.xs[0]", "@.xs[0] = 70",
             ("[Int]", "@.xs", "l[0] = 70")),
    "rows": ("", "var rows: [[Int]]", "self.rows = [[r, r + 1], [r, r]]", "self.rows[0][0]",
             "@.rows[0][0] = 70", ("[Int]", "@.rows[0]", "l[0] = 70")),
    "points": ("", "var ps: [Pt]", "self.ps = [Pt(r), Pt(r + 1)]", "self.ps[0].a", "@.ps[0].a = 70",
               ("Pt", "@.ps[0]", "l.a = 70")),
    "columns": ("", "var ps: [Pt, layout: soa]", "self.ps = []\n        self.ps.push(Pt(r))\n"
                "        self.ps.push(Pt(r + 1))", "self.ps[0].a", "@.ps[0].a = 70",
                ("Pt", "@.ps[0]", "l.a = 70")),
    # What an element owns in a block of its own: a number of an inner
    # list, a list of an element that is an object, what a `Box` in an
    # element holds, the implementor of an element of a list of interface
    # values (the keep records the blocks below the elements).
    "rownumber": ("", "var rows: [[Int]]", "self.rows = [[r, r + 1], [r, r]]", "self.rows[0][0]",
                  "@.rows[0][0] = 70", ("Int", "@.rows[0][0]", "l = 70")),
    "parts": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n}\n",
              "var qs: [Part]", "self.qs = [Part(r), Part(r)]", "self.qs[0].xs[0]",
              "@.qs[0].xs[0] = 70", ("[Int]", "@.qs[0].xs", "l[0] = 70")),
    "boxes": ("", "var bs: [Box[Pt]]", "self.bs = []\n        self.bs.push(Box[Pt](Pt(r)))",
              "self.bs[0].unwrap().a", "@.bs[0].unwrap().a = 70", None),
    "ifaces": ("interface Shape {\n    readonly func total() -> Int\n    func change()\n}\n"
               "object Circle impl Shape {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1] }\n"
               "    readonly func total() -> Int { return self.xs[0] }\n"
               "    func change() { self.xs[0] = 70 }\n}\n"
               "object Dot impl Shape {\n    var n: Int\n    init(n: Int) { self.n = n }\n"
               "    readonly func total() -> Int { return self.n }\n"
               "    func change() { self.n = 70 }\n}\n",
               "var ss: [Shape]", "self.ss = [Dot(r), Circle(r)]", "self.ss[0].total()",
               "@.ss[0].change()", ("Shape", "@.ss[0]", "l.change()")),
    # A second `Box` type in the program (each has its own record), an
    # interface value in an element whose implementor lies in a cell of
    # its own, rows of columns that own lists, the cell of a payload of an
    # enum value, lists three deep.
    "boxtwo": ("object Other {\n    var n: Int\n    init(n: Int) { self.n = n }\n}\n"
               "var spare = Box[Other](Other(1))\n",
               "var b: Box[Pt]", "self.b = Box[Pt](Pt(r))", "self.b.unwrap().a",
               "@.b.unwrap().a = 70", None),
    "holders": ("interface Shape {\n    readonly func total() -> Int\n    func change()\n}\n"
                "object Big impl Shape {\n    var n: Int\n    var p0: Int\n    var p1: Int\n    var p2: Int\n"
                "    var p3: Int\n    var p4: Int\n    var p5: Int\n    var p6: Int\n"
                "    init(n: Int) {\n        self.n = n\n        self.p0 = 0\n        self.p1 = 0\n"
                "        self.p2 = 0\n        self.p3 = 0\n        self.p4 = 0\n        self.p5 = 0\n"
                "        self.p6 = 0\n    }\n"
                "    readonly func total() -> Int { return self.n }\n"
                "    func change() { self.n = 70 }\n}\n"
                "object Dot impl Shape {\n    var n: Int\n    init(n: Int) { self.n = n }\n"
                "    readonly func total() -> Int { return self.n }\n"
                "    func change() { self.n = 70 }\n}\n"
                "object Holder {\n    var s: Shape\n    init(r: Int) { self.s = Big(r) }\n}\n"
                "var small: Shape = Dot(1)\n",
                "var hs: [Holder]", "self.hs = [Holder(r), Holder(r + 1)]",
                "self.hs[0].s.total()", "@.hs[0].s.change()", ("Shape", "@.hs[0].s", "l.change()")),
    "colparts": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n}\n",
                 "var qs: [Part, layout: soa]", "self.qs = []\n        self.qs.push(Part(r))\n"
                 "        self.qs.push(Part(r))", "self.qs[0].xs[0]", "@.qs[0].xs[0] = 70",
                 ("Part", "@.qs[0]", "l.xs[0] = 70")),
    "payloads": ("enum Load {\n    Empty,\n    Cell(Box[Pt]),\n}\n"
                 "func first(l: Load) -> Int {\n    match l {\n"
                 "        Load.Cell(b) -> { return b.unwrap().a }\n"
                 "        Load.Empty -> { return 0 }\n    }\n    return 0\n}\n",
                 "var ls: [Load]", "self.ls = []\n        self.ls.push(Load.Cell(Box[Pt](Pt(r))))",
                 "first(self.ls[0])",
                 "match @.ls[0] {\n            Load.Cell(b) -> { b.unwrap().bump() }\n"
                 "            else -> {}\n        }", None),
    "deep": ("", "var ds: [[[Int]]]", "self.ds = [[[r, r + 1]], [[r]]]", "self.ds[0][0][0]",
             "@.ds[0][0][0] = 70", ("[Int]", "@.ds[0][0]", "l[0] = 70")),
    # A `StringBuilder` in an element (its header lies in the element),
    # and numbers of a width a `Simd` value is stored with.
    "builders": ("object Row {\n    var k: Int\n    var sb: StringBuilder\n    init(r: Int) {\n"
                 "        self.k = r\n        self.sb = StringBuilder.with_capacity(64)\n"
                 "        self.sb.push_byte(UInt8(r))\n    }\n}\n",
                 "var rows: [Row]", "self.rows = []\n        self.rows.push(Row(r))",
                 "Int(self.rows[0].sb.bytes()[0])",
                 "@.rows[0].sb.clear()\n        @.rows[0].sb.push_byte(UInt8(70))",
                 ("StringBuilder", "@.rows[0].sb", "l.clear()\n    l.push_byte(UInt8(70))")),
    "wides": ("", "var xs: [Int64]", "self.xs = [Int64(r), Int64(r), Int64(r), Int64(r)]",
              "Int(self.xs[0])", "@.xs[0] = Int64(70)", ("[Int64]", "@.xs", "l[0] = Int64(70)")),
    "names": ("", "var names: [String]", 'self.names = ["abc"]', "self.names[0].len()",
              '@.names[0] = "a longer name than the first one was"', None),
    "part": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n}\n",
             "var p: Part", "self.p = Part(r)", "self.p.xs[0]", "@.p.xs[0] = 70",
             ("Part", "@.p", "l.xs[0] = 70")),
    "array": ("object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r, r + 1, r + 2] }\n}\n",
              "var ps: [Part; 2]", "self.ps = [Part(r), Part(r)]", "self.ps[1].xs[0]",
              "@.ps[1].xs[0] = 70", ("Part", "@.ps[1]", "l.xs[0] = 70")),
    "box": ("", "var b: Box[Pt]", "self.b = Box[Pt](Pt(r))", "self.b.unwrap().a",
            "@.b.unwrap().a = 70", None),
    # What a value of a map names (#3029): `get` and a loop lend a value
    # that is or holds a `Box`, an interface value or a `nocopy` object,
    # so what it owns is the block of the value in the table.
    "mapbox": ("", "var m: Map[Int, Box[Pt]]",
               "self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))",
               "self.m.get(0).unwrap().a", "@.m.get(0).unwrap().a = 70", None),
    "mapboxbump": ("", "var m: Map[Int, Box[Pt]]",
                   "self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))",
                   "self.m.get(0).unwrap().a", "@.m.get(0).unwrap().bump()", None),
    "mapboxloop": ("", "var m: Map[Int, Box[Pt]]",
                   "self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))",
                   "self.m.get(0).unwrap().a", "for (k, b) in @.m { b.unwrap().a = 70 }", None),
    # (a table that has grown and has a slot whose value was removed)
    "mapboxmany": ("", "var m: Map[Int, Box[Pt]]",
                   "self.m = Map[Int, Box[Pt]]()\n        for i in range(40) { self.m.put(i, Box[Pt](Pt(r))) }\n"
                   "        for i in range(20) { self.m.remove(i) }",
                   "self.m.get(39).unwrap().a", "@.m.get(39).unwrap().a = 70", None),
    "mapboxes": ("", "var m: Map[Int, [Box[Pt]]]",
                 "self.m = Map[Int, [Box[Pt]]]()\n        self.m.put(0, [Box[Pt](Pt(r))])",
                 "self.m.get(0)[0].unwrap().a", "@.m.get(0)[0].unwrap().a = 70", None),
    "mapmap": ("", "var m: Map[Int, Map[Int, Box[Pt]]]",
               "self.m = Map[Int, Map[Int, Box[Pt]]]()\n        var inner = Map[Int, Box[Pt]]()\n"
               "        inner.put(0, Box[Pt](Pt(r)))\n        self.m.put(0, inner.take())",
               "self.m.get(0).get(0).unwrap().a", "@.m.get(0).get(0).unwrap().a = 70", None),
    "mapobject": ("object Part {\n    var b: Box[Pt]\n    init(r: Int) { self.b = Box[Pt](Pt(r)) }\n}\n",
                  "var m: Map[Int, Part]", "self.m = Map[Int, Part]()\n        self.m.put(0, Part(r))",
                  "self.m.get(0).b.unwrap().a", "@.m.get(0).b.unwrap().a = 70", None),
    "mapenum": ("enum Load {\n    Empty,\n    Cell(Box[Pt]),\n}\n"
                "func first(l: Load) -> Int {\n    match l {\n"
                "        Load.Cell(b) -> { return b.unwrap().a }\n"
                "        Load.Empty -> { return 0 }\n    }\n    return 0\n}\n",
                "var m: Map[Int, Load]",
                "self.m = Map[Int, Load]()\n        self.m.put(0, Load.Cell(Box[Pt](Pt(r))))",
                "first(self.m.get(0))",
                "match @.m.get(0) {\n            Load.Cell(b) -> { b.unwrap().bump() }\n"
                "            else -> {}\n        }", None),
    "mapnocopy": ("nocopy object Part {\n    var xs: [Int]\n    init(r: Int) { self.xs = [r] }\n"
                  "    func bump() { self.xs[0] = 70 }\n}\n",
                  "var m: Map[Int, Part]", "self.m = Map[Int, Part]()\n        self.m.put(0, Part(r))",
                  "self.m.get(0).xs[0]", "@.m.get(0).bump()", None),
    # An implementor in a cell of its own, and one that owns a list.
    "mapiface": (MAP_SHAPES, "var m: Map[Int, Shape]",
                 "self.m = Map[Int, Shape]()\n        self.m.put(0, Big(r))",
                 "self.m.get(0).total()", "@.m.get(0).change()", None),
    "mapifacelist": (MAP_SHAPES, "var m: Map[Int, Shape]",
                     "self.m = Map[Int, Shape]()\n        self.m.put(0, Row(r))",
                     "self.m.get(0).total()", "@.m.get(0).change()", None),
    "listofmaps": ("object Row {\n    var m: Map[Int, Box[Pt]]\n    init(r: Int) {\n"
                   "        self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))\n    }\n}\n",
                   "var rows: [Row]", "self.rows = [Row(r), Row(r + 1)]",
                   "self.rows[0].m.get(0).unwrap().a", "@.rows[0].m.get(0).unwrap().a = 70", None),
    "boxofmap": ("object Row {\n    var m: Map[Int, Box[Pt]]\n    init(r: Int) {\n"
                 "        self.m = Map[Int, Box[Pt]]()\n        self.m.put(0, Box[Pt](Pt(r)))\n    }\n}\n",
                 "var b: Box[Row]", "self.b = Box[Row](Row(r))",
                 "self.b.unwrap().m.get(0).unwrap().a", "@.b.unwrap().m.get(0).unwrap().a = 70", None),
}
# An array of fixed size of objects that own a list is copied whole for a
# by-value parameter, lists included: the callee reads the value as it was
# whatever is written, and nothing stops.
OBJECT_COPIED = {"array"}
# The kinds with a map (the cells `table_`).
TABLE_KINDS = [k for k in OBJECT_KINDS if k.startswith("map")] + ["listofmaps", "boxofmap"]
OBJECT_PLACES = {
    "global": ("var w = Wide(3)\n", "w"),
    "element": ("var ws: [Wide] = [Wide(3), Wide(4)]\n", "ws[0]"),
    "field": ("object Keeper {\n    var w: Wide\n    init() { self.w = Wide(3) }\n}\nvar k = Keeper()\n",
              "k.w"),
}
# way: what it is held to. `stop`: the callee would read the mix. `run`:
# the callee reads the value as it was at the call.
OBJECT_WAYS = {
    "by_name": "stop",          # the fields assigned by name under the call
    "method": "stop",           # a method of the object
    "var_object": "stop",       # the object given to a `var` parameter
    "var_part": "stop",         # the list, or the element, given to a `var` parameter
    "handed_before": "stop",    # ... before the call started, written by a function value
    "later": "stop",            # a later argument of the same call
    "named": "stop",            # a function the callee calls by name
    "copy_parameter": "stop",   # lent from a by-value parameter that is a copy of the place
    "readonly_receiver": "stop",  # lent from the receiver of a readonly method
    "number": "run",            # only a number is changed
    "reads": "run",             # only read
    "other": "run",             # another object of the type is written
    "local": "run",             # a list of the function is written
    "after": "run",             # written once the call is over
    "before": "run",            # written before the call
}
# Ways that only some kinds have.
OBJECT_ONLY = {
    "sort": ("ints", "stop", "@.r += 100\n        @.xs[0] = 90\n        @.xs.sort()"),
    "reverse": ("ints", "stop", "@.r += 100\n        @.xs.reverse()"),
    "view": ("ints", "stop", "@.r += 100\n        var m = @.xs.view_mut()\n        m[0] = 70"),
    "view_fill": ("ints", "stop", "@.r += 100\n        @.xs.view_mut().fill(70)"),
    "plus": ("ints", "stop", "@.r += 100\n        @.xs[0] += 67"),
    "element_method": ("points", "stop", "@.r += 100\n        @.ps[0].bump()"),
    "element_whole": ("points", "stop", "@.r += 100\n        @.ps[0] = Pt(70)"),
    "inner_push": ("rows", "stop", "@.r += 100\n        @.rows[0].push(70)"),
    "inner_sort": ("rows", "stop", "@.r += 100\n        @.rows[0][1] = 0\n        @.rows[0].sort()"),
    "inner_whole": ("rows", "stop", "@.r += 100\n        @.rows[0] = [70, 71]"),
    "inner_view": ("rows", "stop", "@.r += 100\n        var m = @.rows[0].view_mut()\n        m[0] = 70"),
    "second_implementor": ("ifaces", "stop", "@.r += 100\n        @.ss[1].change()"),
    # An element added within the capacity under the call is not one the
    # call reads: writing it goes on (the list was left with room).
    "pushed_written": ("ints", "run", "@.xs.push(1)\n        @.xs[3] = 9",
                       "@.xs.push(1)\n    @.xs.push(1)\n    @.xs.pop()\n    @.xs.pop()"),
    "column_pushed_written": ("columns", "run", "@.ps.push(Pt(1))\n        @.ps[2].a = 9",
                              "@.ps.push(Pt(1))\n    @.ps.push(Pt(1))\n    @.ps.pop()\n    @.ps.pop()"),
    # The cell of a `Box` in an element given back while the call reads it.
    "box_free": ("boxes", "stop", "@.r += 100\n        @.bs[0].free()"),
    "spare_commit": ("rows", "stop", "@.r += 100\n        val m = @.rows[0].spare(4)\n"
                     "        m[0] = 5\n        @.rows[0].commit(1)"),
    "simd_store": ("wides", "stop", "@.r += 100\n        var m = @.xs.view_mut()\n"
                   "        Simd[Int64, 2].splat(70).store(m, 0)"),
    "builder_push_str": ("builders", "stop", "@.r += 100\n        @.rows[0].sb.push_str(\"abc\")"),
    "len": ("ints", "run", "sink(@.xs.len())"),
    "contains": ("ints", "run", "if @.xs.contains(3) { sink(1) }"),
}
OBJECT_HEAD = """object Pt {
    var a: Int
    init(a: Int) { self.a = a }
    func bump() { self.a = 70 }
}
%sobject Wide {
    var r: Int
    %s
    init(r: Int) {
        self.r = r
        %s
    }
    readonly func total() -> Int { return %s + self.r }
    func change() {
        self.r += 100
        %s
    }
    readonly func lend(f: func() -> Void) -> Int { return read(self, f) }
}
func sink(n: Int) {}
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
func via(v: Wide, f: func() -> Void) -> Int { return read(v, f) }
func two(v: Wide, n: Int) -> Int { return v.total() }
func poke(var v: Wide) {
    v.r += 100
    %s
}
"""


def object_program(kind, place, way):
    """The text of one program and what it is held to, or None."""
    before, field, init, read, write, var_part = OBJECT_KINDS[kind]
    top, at = OBJECT_PLACES[place]
    w = lambda text: text.replace("@", at)
    head = OBJECT_HEAD % (before, field, init, read, write.replace("@", "self"), write.replace("@", "v"))
    want = OBJECT_WAYS.get(way)
    direct = '    println("direct {%s.total()}")\n' % at
    call = "read(%s, func() {\n        %%s\n    })" % at
    extra, pre, post = "", "", ""
    if way in OBJECT_ONLY:
        only, want, stmts = OBJECT_ONLY[way][:3]
        if only != kind:
            return None
        call = call % w(stmts)
        if len(OBJECT_ONLY[way]) > 3:
            pre = "    %s\n" % w(OBJECT_ONLY[way][3])
    elif way == "by_name":
        call = call % w("@.r += 100\n        " + write)
    elif way == "method":
        call = call % w("@.change()")
    elif way == "var_object":
        call = call % w("poke(@)")
    elif way == "var_part":
        if not var_part:
            return None
        extra = "func part(var l: %s) { %s }\n" % (var_part[0], var_part[2])
        call = call % w("@.r += 100\n        part(" + var_part[1] + ")")
    elif way == "handed_before":
        if not var_part:
            return None
        extra = ("func helper(var l: %s) -> Int {\n    return read(%s, func() {\n        %s\n"
                 "        %s\n    })\n}\n" % (var_part[0], at, w("@.r += 100"), var_part[2]))
        call = "helper(%s)" % w(var_part[1])
    elif way == "later":
        extra = "func late() -> Int {\n    %s\n    return 0\n}\n" % w("@.r += 100\n    " + write)
        call = "two(%s, late())" % at
    elif way == "named":
        extra = ("func late() {\n    %s\n}\nfunc read_named(v: Wide) -> Int {\n    late()\n"
                 "    return v.total()\n}\n" % w("@.r += 100\n    " + write))
        call = "read_named(%s)" % at
    elif way == "copy_parameter":
        call = "via(%s, func() {\n        %s\n    })" % (at, w("@.r += 100\n        " + write))
    elif way == "readonly_receiver":
        call = "%s.lend(func() {\n        %s\n    })" % (at, w("@.r += 100\n        " + write))
    elif way == "number":
        call = call % w("@.r += 100")
    elif way == "reads":
        call = call % w("sink(@.total())")
    elif way == "other":
        extra = "var o = Wide(9)\n"
        call = call % ("o.r += 100\n        " + write.replace("@", "o"))
    elif way == "local":
        call = call % "var l = [1, 2, 3]\n        l[0] = 70\n        sink(l[0])"
    elif way == "after":
        call = call % w("sink(@.total())")
        post = "    %s\n" % w("@.change()")
    elif way == "before":
        call = call % w("sink(@.total())")
        pre = "    %s\n" % w("@.change()")
    else:
        raise ValueError(way)
    if kind in OBJECT_COPIED:
        want = "run"
    text = (head + top + extra + "func main() {\n" + pre + direct + "    val got = " + call +
            '\n    println("callee {got}")\n' + post + '    println("end")\n}\n')
    return text, want


def object_cells():
    for kind in OBJECT_KINDS:
        for place in OBJECT_PLACES:
            for way in list(OBJECT_WAYS) + list(OBJECT_ONLY):
                made = object_program(kind, place, way)
                if made:
                    group = "table" if kind in TABLE_KINDS else "object"
                    yield "%s_%s_%s_%s" % (group, kind, place, way), made[0], made[1]


# The cells that were held as gaps by #2876 (and one by #1832) until the
# write itself asked: each must stop now.
CLOSED = ["plain_object", "handed_out_before", "readonly_receiver", "object_parameter",
          "array_parameter", "stage_array_large", "narrowed_field", "narrowed_field_large",
          "narrowed_local_var_parameter", "for_array", "for_bounded_vector", "map_get",
          "closure_holds_box_pointer", "readonly_method_writes_box",
          "lists_nested_15_var_parameter", "chain_of_17_objects",
          "map_box_cell", "map_box_cell_in_element", "map_below_20_objects",
          "map_value_of_20_objects", "map_in_array_loop_variable",
          "named_in_array_loop", "named_in_array_loop_part", "named_in_bounded_vector_loop",
          "named_in_bounded_vector_loop_part", "interface_in_array_loop",
          "cell_written_by_callee_with_a_lock"]


# ── A task started under the call (#3029) ───────────────────────────────────
# The record of the lent bytes is that of a thread. It is told to the tasks
# the thread starts and to who receives its messages, and they tell on the
# same ways what they wrote there (#3088). A task its block always waits for
# stops at the write; for any other what waits for it stops (an `await`
# anywhere, the end of its pool, a `recv`), where the entry is still in
# force. A task that outlives the call writes freely.
TASK_HEAD = """object Pt {
    var a: Int
    init(a: Int) { self.a = a }
}
object Wide {
    var r: Int
    var xs: [Int]
    var b: Box[Pt]
    var m: Map[Int, Box[Pt]]
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1, r + 2]
        self.b = Box[Pt](Pt(r))
        self.m = Map[Int, Box[Pt]]()
        self.m.put(0, Box[Pt](Pt(r)))
    }
    readonly func total() -> Int {
        return (self.xs[0] + self.b.unwrap().a + self.m.get(0).unwrap().a) * 10 + self.r
    }
}
var w = Wide(3)
var o = Wide(9)
func sink(n: Int) {}
func write() { @W }
func number() { w.r += 100 }
func other() { o.xs[0] = 70 }
func peek() { sink(o.total()) }
func through(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
"""
TASK_WRITES = {
    "list": "w.xs[0] = 70",
    "box": "w.b.unwrap().a = 70",
    "map": "w.m.get(0).unwrap().a = 70",
}
TASK_GO = """func main() {
    println("direct {w.total()}")
    val got = go(w)
    println("callee {got}")
    println("end")
}
"""
# way: (what the program does, functions, main or None for TASK_GO)
TASK_WAYS = {
    "awaited": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") { @W }
    await t
    return v.total()
}
""", None),
    "value": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") {
        write()
        return 1
    }
    val k = await t
    return v.total() + k * 0
}
""", None),
    # The task answers on a channel before it is awaited: the write itself
    # stops, or the callee would act on the mix first.
    "answers_then_awaited": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val c = Channel[Int](1)
    val t = spawn("a") {
        write()
        c.send(1)
    }
    val k = c.recv()
    println("acts on {v.total() + k * 0}")
    await t
    return v.total()
}
""", None),
    "later_operand": ("stop", """func job() -> Int {
    w.r += 100
    val t = spawn("a") {
        write()
        return 1
    }
    return await t
}
func two(v: Wide, n: Int) -> Int { return v.total() + n * 0 }
func go(v: Wide) -> Int { return two(w, job()) }
""", None),
    "function_value": ("stop", """func go(v: Wide) -> Int {
    return through(v, func() {
        w.r += 100
        val t = spawn("a") { write() }
        await t
    })
}
""", None),
    "nested": ("stop", """func inner() -> Int {
    val u = spawn("b") { write() }
    await u
    return 1
}
func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") { return inner() }
    val k = await t
    return v.total() + k * 0
}
""", None),
    # The outer task may outlive the call for all its starter knows, and
    # the inner is always awaited: what it wrote is handed on.
    "nested_handed_on": ("stop", """func inner() -> Int {
    val u = spawn("b") { write() }
    await u
    return 1
}
func start() -> Task[Int] {
    val t = spawn("a") { return inner() }
    return t.take()
}
func go(v: Wide) -> Int {
    w.r += 100
    val t = start()
    val k = await t
    return v.total() + k * 0
}
""", None),
    "returned": ("stop", """func start() -> Task[Int] {
    val t = spawn("a") {
        write()
        return 1
    }
    return t.take()
}
func go(v: Wide) -> Int {
    w.r += 100
    val t = start()
    val k = await t
    return v.total() + k * 0
}
""", None),
    "handed": ("stop", """func fin(var t: Task[Int]) -> Int { return await t }
func go(v: Wide) -> Int {
    w.r += 100
    var t = spawn("a") {
        write()
        return 1
    }
    val k = fin(t)
    return v.total() + k * 0
}
""", None),
    "in_list": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    var ts: [Task[Int]] = []
    val t = spawn("a") {
        write()
        return 1
    }
    ts.push(t.take())
    val k = await ts[0]
    return v.total() + k * 0
}
""", None),
    "branch": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") { write() }
    if w.r > 0 { await t }
    return v.total()
}
""", None),
    "pool_awaited": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val p = Pool("p", 2)
    val t = spawn("a", p) { write() }
    await t
    return v.total()
}
""", None),
    "pool_ends": ("stop", """func job() {
    val p = Pool("p", 2)
    spawn("a", p) { write() }
}
func go(v: Wide) -> Int {
    w.r += 100
    job()
    return v.total()
}
""", None),
    "pool_ends_handle": ("stop", """func job() {
    val p = Pool("p", 2)
    val t = spawn("a", p) { write() }
}
func go(v: Wide) -> Int {
    w.r += 100
    job()
    return v.total()
}
""", None),
    # What must run.
    "number": ("run", """func go(v: Wide) -> Int {
    val t = spawn("a") { number() }
    await t
    return v.total()
}
""", None),
    "reads": ("run", """func go(v: Wide) -> Int {
    val t = spawn("a") { sink(w.total()) }
    await t
    return v.total()
}
""", None),
    "other_value": ("run", """func go(v: Wide) -> Int {
    val t = spawn("a") { other() }
    await t
    return v.total()
}
""", None),
    # The task may write while the call that started it still runs or after
    # it: nothing stops, whichever is faster, and it is awaited after the
    # call, where another call with the same frame was started and ended.
    "outlives": ("run", """func start(v: Wide) -> Task[Int] {
    val k = v.total()
    val t = spawn("a") {
        write()
        return k
    }
    return t.take()
}
func go(v: Wide) -> Int { return v.total() }
""", """func main() {
    println("direct {w.total()}")
    val t = start(w)
    val got = await t
    for i in range(50) {
        val u = start(w)
        sink(go(o))
        sink(await u)
    }
    println("callee {got}")
    println("end")
}
"""),
    "before_the_call": ("run", """func go(v: Wide) -> Int { return v.total() }
""", """func main() {
    val t = spawn("a") { write() }
    await t
    println("direct {w.total()}")
    println("callee {go(w)}")
    println("end")
}
"""),
    "pool_of_reads": ("run", """func job() {
    val p = Pool("p", 2)
    for i in range(20) { spawn("a", p) { peek() } }
}
func go(v: Wide) -> Int { return v.total() }
""", """func main() {
    println("direct {w.total()}")
    println("callee {through(w, job)}")
    println("end")
}
"""),
    # What orders the write and the read is a channel and no `await`
    # (#3088).
    "channel_no_handle": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val c = Channel[Int](1)
    spawn("a") {
        write()
        c.send(1)
    }
    val k = c.recv()
    return v.total() + k * 0
}
""", None),
    # Started before the call, released by a message and awaited under it.
    "channel_awaited": ("stop", """val gate = Channel[Int](1)
func fin(v: Wide, var t: Task[Int]) -> Int {
    w.r += 100
    gate.send(1)
    val k = await t
    return v.total() + k * 0
}
func go(v: Wide) -> Int { return 0 }
""", """func main() {
    println("direct {w.total()}")
    var t = spawn("a") {
        val g = gate.recv()
        write()
        return g
    }
    println("callee {fin(w, t)}")
    println("end")
}
"""),
    "channel_worker": ("stop", """val jobs = Channel[Int](1)
val done = Channel[Int](1)
func serve() {
    val j = jobs.recv()
    write()
    done.send(j)
}
func go(v: Wide) -> Int {
    w.r += 100
    jobs.send(1)
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    val t = spawn("worker") { serve() }
    println("direct {w.total()}")
    println("callee {go(w)}")
    await t
    println("end")
}
"""),
    # The job passes through two workers, and so does the answer.
    "channel_passed_on": ("stop", """val jobs = Channel[Int](1)
val next = Channel[Int](1)
val last = Channel[Int](1)
val done = Channel[Int](1)
func first() { next.send(jobs.recv()) }
func second() {
    val j = next.recv()
    write()
    last.send(j)
}
func third() { done.send(last.recv()) }
func go(v: Wide) -> Int {
    w.r += 100
    jobs.send(1)
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    val a = spawn("a") { first() }
    val b = spawn("b") { second() }
    val c = spawn("c") { third() }
    println("direct {w.total()}")
    println("callee {go(w)}")
    await a
    await b
    await c
    println("end")
}
"""),
    # The answer goes to a task that is awaited, not to the callee.
    "channel_then_await": ("stop", """val done = Channel[Int](1)
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a") {
        write()
        done.send(1)
    }
    val t = spawn("b") { return done.recv() }
    val k = await t
    return v.total() + k * 0
}
""", None),
    # The second `send` waits until the task has taken the first item out.
    "channel_full": ("stop", """val jobs = Channel[Int](1)
func serve() {
    write()
    sink(jobs.recv())
    sink(jobs.recv())
}
func go(v: Wide) -> Int {
    w.r += 100
    val t = spawn("a") { serve() }
    jobs.send(1)
    jobs.send(2)
    println("acts on {v.total()}")
    await t
    return v.total()
}
""", None),
    # The same, and the task is not known to be awaited.
    "channel_full_no_handle": ("stop", """val jobs = Channel[Int](1)
func serve() {
    write()
    sink(jobs.recv())
    sink(jobs.recv())
}
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a") { serve() }
    jobs.send(1)
    jobs.send(2)
    return v.total()
}
""", None),
    # A worker that serves many calls: only the last of its jobs writes.
    "channel_worker_loop": ("stop", """val jobs = Channel[Int](4)
val done = Channel[Int](4)
func serve() {
    while true {
        val j = jobs.recv()
        if j < 0 { return }
        if j == 9 { write() }
        done.send(j)
    }
}
func go(v: Wide, j: Int) -> Int {
    jobs.send(j)
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    val t = spawn("worker") { serve() }
    println("direct {w.total()}")
    for i in range(8) { sink(go(w, i)) }
    println("callee {go(w, 9)}")
    jobs.send(-1)
    await t
    println("end")
}
"""),
    # The channel lies in an object the task and the callee share.
    "channel_shared_handle": ("stop", """func serve(c: shared Channel[Int], d: shared Channel[Int]) {
    val j = c.recv()
    write()
    d.send(j)
}
func ask(v: Wide, c: shared Channel[Int], d: shared Channel[Int]) -> Int {
    w.r += 100
    c.send(1)
    val k = d.recv()
    return v.total() + k * 0
}
func go(v: Wide) -> Int { return 0 }
""", """func main() {
    val c = shared Channel[Int](1)
    val d = shared Channel[Int](1)
    val t = spawn("worker") { serve(c, d) }
    println("direct {w.total()}")
    println("callee {ask(w, c, d)}")
    await t
    println("end")
}
"""),
    "channel_pool_worker": ("stop", """val jobs = Channel[Int](1)
val done = Channel[Int](1)
func serve() {
    val j = jobs.recv()
    write()
    done.send(j)
}
func go(v: Wide) -> Int {
    w.r += 100
    jobs.send(1)
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    println("direct {w.total()}")
    val p = Pool("p", 2)
    spawn("a", p) { serve() }
    println("callee {go(w)}")
    println("end")
}
"""),
    # No item comes any more: the close says that the writing is done.
    "channel_close": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val c = Channel[Int](1)
    spawn("a") {
        write()
        c.close()
    }
    if c.next() != null { return 0 }
    return v.total()
}
""", None),
    # The item is received in a turn of a parallel `for`.
    "channel_loop_turn": ("stop", """val done = Channel[Int](4)
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a") {
        write()
        done.send(1)
    }
    for i in range(1) parallel { sink(done.recv()) }
    return v.total()
}
""", None),
    # What a channel carries and must run. The write was before the call.
    "channel_before_the_call": ("run", """val ready = Channel[Int](1)
val done = Channel[Int](1)
func go(v: Wide) -> Int {
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    val t = spawn("a") {
        write()
        ready.send(1)
        done.send(1)
    }
    sink(ready.recv())
    println("direct {w.total()}")
    println("callee {go(w)}")
    await t
    println("end")
}
"""),
    # The answer is received after the call, where another call with the
    # same frame has begun and ended.
    "channel_after_the_call": ("run", """val jobs = Channel[Int](1)
val done = Channel[Int](1)
func serve() {
    for i in range(50) {
        val j = jobs.recv()
        write()
        done.send(j)
    }
}
func start(v: Wide) -> Int {
    val k = v.total()
    jobs.send(1)
    return k
}
func go(v: Wide) -> Int { return v.total() }
""", """func main() {
    val t = spawn("worker") { serve() }
    println("direct {w.total()}")
    println("callee {start(w)}")
    sink(done.recv())
    for i in range(49) {
        sink(start(w))
        sink(go(o))
        sink(done.recv())
        sink(go(w))
    }
    await t
    println("end")
}
"""),
    "channel_other_value": ("run", """val jobs = Channel[Int](1)
val done = Channel[Int](1)
func serve() {
    val j = jobs.recv()
    other()
    number()
    sink(w.total())
    done.send(j)
}
func go(v: Wide) -> Int {
    jobs.send(1)
    val k = done.recv()
    return v.total() + k * 0
}
""", """func main() {
    val t = spawn("worker") { serve() }
    println("direct {w.total()}")
    println("callee {go(w)}")
    await t
    println("end")
}
"""),
    # What orders the write is a lock or an atomic, which waits for no
    # certain task: the callee is given a copy (#3098, `order_` below).
    "lock_polled": ("run", """val m = Mutex[Int](0)
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a") {
        write()
        m.lock().set(1)
    }
    while m.lock().get() == 0 {}
    return v.total()
}
""", None),
    "atomic_polled": ("run", """val m = AtomicBool.new(false)
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a") {
        write()
        m.set(true)
    }
    while not m.get() {}
    return v.total()
}
""", None),
    # Two workers report on one full channel. The callee waits for the
    # second, which does not wait for the first: its write, made after the
    # callee has read, stops nothing in any run.
    "channel_reports_shared": ("run", """val ja = Channel[Int](1)
val jb = Channel[Int](1)
val db = Channel[Int](1)
val log = Channel[Int](1)
func first() {
    sink(ja.recv())
    write()
    log.send(1)
}
func second() {
    sink(jb.recv())
    log.send(2)
    db.send(1)
}
func logger() { for i in range(2) { sink(log.recv()) } }
func go(v: Wide) -> Int {
    val k = v.total()
    ja.send(1)
    jb.send(1)
    sink(db.recv())
    return k
}
""", """func main() {
    println("direct {w.total()}")
    val a = spawn("a") { first() }
    val b = spawn("b") { second() }
    val c = spawn("c") { logger() }
    println("callee {go(w)}")
    await a
    await b
    await c
    println("end")
}
"""),
    # The task has no handle, and the end of its pool waits for the `drop`
    # of its result, which writes.
    "pool_drops_result": ("stop", """nocopy object Res {
    var n: Int
    init(n: Int) { self.n = n }
    drop { write() }
}
val gate = Channel[Int](1)
func job() {
    val p = Pool("p", 1)
    if w.r > 0 {
        spawn("a", p) {
            sink(gate.recv())
            return Res(1)
        }
    }
    gate.send(1)
}
func go(v: Wide) -> Int {
    w.r += 100
    job()
    return v.total()
}
""", None),
    # The task that is awaited was started by the one that wrote. The callee
    # waits for the handle with a lock, so it is given a copy (#3098).
    "written_by_starter": ("run", """object Slot {
    var ts: [Task[Int]]
    init() { self.ts = [] }
}
var slot = Slot()
val gate = Channel[Int](1)
val ready = Mutex[Int](0)
func maker() {
    sink(gate.recv())
    write()
    val t = spawn("q") { return 1 }
    slot.ts.push(t.take())
    ready.lock().set(1)
}
func go(v: Wide) -> Int {
    w.r += 100
    gate.send(1)
    while ready.lock().get() == 0 {}
    val k = await slot.ts[0]
    return v.total() + k * 0
}
""", """func main() {
    println("direct {w.total()}")
    val m = spawn("m") { maker() }
    println("callee {go(w)}")
    await m
    println("end")
}
"""),
    # A pool that was open before the call and ends under it.
    "pool_open_before": ("stop", """var p = Pool("p", 2)
func go(v: Wide) -> Int {
    w.r += 100
    spawn("a", p) { write() }
    p = Pool("q", 1)
    return v.total()
}
""", None),
    # The end of a TaskGroup waits for its tasks as the end of a pool does,
    # and its other waits as an `await` (#3348).
    "group_ends": ("stop", """func job() {
    val g = TaskGroup()
    spawn("a", g) { write() }
}
func go(v: Wide) -> Int {
    w.r += 100
    job()
    return v.total()
}
""", None),
    "group_drops_result": ("stop", """nocopy object Res {
    var n: Int
    init(n: Int) { self.n = n }
    drop { write() }
}
val gate = Channel[Int](1)
func job() {
    val g = TaskGroup()
    spawn("a", g) {
        sink(gate.recv())
        return Res(1)
    }
    gate.send(1)
}
func go(v: Wide) -> Int {
    w.r += 100
    job()
    return v.total()
}
""", None),
    "group_within": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val g = TaskGroup()
    val t = spawn("a", g) {
        write()
        return 1
    }
    val k = g.await_within(60000, t)
    return v.total() + k * 0
}
""", None),
    "group_race": ("stop", """func go(v: Wide) -> Int {
    w.r += 100
    val g = TaskGroup()
    val a = spawn("a", g) { return 1 }
    val b = spawn("b", g) {
        write()
        return 2
    }
    val k = g.race([a.take(), b.take()]).sum()
    return v.total() + k * 0
}
""", None),
    "group_recv_or_stop": ("stop", """func pair() -> Int {
    val c = Channel[Int](1)
    val g = TaskGroup()
    spawn("a", g) {
        write()
        if not c.send_or_stop(1) { println("not sent") }
    }
    val r = c.recv_or_stop()
    if r == null { return 0 }
    return r
}
func go(v: Wide) -> Int {
    w.r += 100
    val k = pair()
    return v.total() + k * 0
}
""", None),
    "group_of_reads": ("run", """func job() {
    val g = TaskGroup()
    for i in range(20) { spawn("a", g) { peek() } }
}
func go(v: Wide) -> Int { return v.total() }
""", """func main() {
    println("direct {w.total()}")
    println("callee {through(w, job)}")
    println("end")
}
"""),
}


def task_cells():
    for way, (want, funcs, body) in TASK_WAYS.items():
        for kind, write in TASK_WRITES.items():
            text = (("import atomic\n" if "Atomic" in funcs else "") + TASK_HEAD + funcs + (body or TASK_GO)).replace("@W", write)
            yield "task_%s_%s" % (way, kind), text, want


# What an operation is given by value where a lock or an atomic orders the
# write of another task (#3098): a copy, so it reads the value as it was at
# the call, whatever the task wrote and whoever was faster.
# kind: (declarations, type, value made of `r`, what reads `@`, the write in
# place on `@`)
ORDER_KINDS = {
    "list": ("", "[Int]", "[r, r + 1]", "@[0]", "@[0] = 70"),
    "list_replaced": ("", "[Int]", "[r, r + 1]", "@[0]", "@ = [70, 71, 72]"),
    "rows": ("", "[[Int]]", "[[r], [r + 1]]", "@[0][0]", "@[0][0] = 70"),
    "rowset": ("", "[[Int]]", "[[r], [r + 1]]", "@[0][0]", "@[0] = [70, 71]"),
    "names": ("", "[String]", '["a name of some length {r}"]', "@[0].len()",
              '@[0] = "another name, which is a longer one"'),
    "text": ("", "String", '"a name of some length {r}"', "@.len()", '@ = "another name, which is longer"'),
    "objects": ("", "[Pt]", "[Pt(r), Pt(r + 1)]", "@[0].x", "@[0].x = 70"),
    "columns": ("", "[Pt, layout: soa]", "[Pt(r), Pt(r + 1)]", "@[0].x", "@[0].x = 70"),
    "map": ("", "Map[Int, Int]", "made_map(r)", "@.get(0)", "@.put(0, 70)"),
    "map_text": ("", "Map[String, String]", "text_map(r)", '@.get("k").len()',
                 '@.put("k", "a longer value than it was {w.r}")'),
    "map_list": ("", "Map[Int, [Int]]", "list_map(r)", "@.get(0)[0]", "@.put(0, [70])"),
    "set": ("", "Set[Int]", "made_set(r)", "@.len()", "@.add(70)"),
    "box": ("", "Box[Pt]", "Box[Pt](Pt(r))", "@.unwrap().x", "@ = Box[Pt](Pt(70))"),
    "box_inside": ("", "Box[Pt]", "Box[Pt](Pt(r))", "@.unwrap().x", "@.unwrap().x = 70"),
    "boxes": ("", "[Box[Pt]]", "made_boxes(r)", "@[0].unwrap().x", "@[0] = Box[Pt](Pt(70))"),
    "part": ("", "Part", "Part(r)", "@.xs[0]", "@.xs[0] = 70"),
    "parts": ("", "[Part]", "[Part(r)]", "@[0].xs[0]", "@[0].xs[0] = 70"),
    "array": ("", "[Part; 2]", "[Part(r), Part(r)]", "@[1].xs[0]", "@[1].xs[0] = 70"),
    "optional": ("", "[Int]?", "[r, r + 1]", "first(@)", "@ = [70, 71]"),
    "tuple": ("", "(Int, [Int])", "(r, [r, r + 1])", "second(@)", "@ = (70, [70])"),
    "enum": ("", "Res", "Res.Many([r, r + 1])", "res_of(@)", "@ = Res.Many([70])"),
    "tree": ("", "Tree", "Tree.Node(Tree.Leaf([r]), r)", "tree_of(@)", "@ = Tree.Node(Tree.Leaf([70]), 70)"),
    "iface": ("", "Kind", "Sm(r)", "@.of()", "@.set()"),
    "iface_large": ("", "Kind", "Lg(r)", "@.of()", "@.set()"),
    "ifaces": ("", "[Kind]", "[Sm(r), Lg(r)]", "@[0].of() + @[1].of()", "@[1].set()"),
    "ifaces_replaced": ("", "[Kind]", "[Sm(r), Lg(r)]", "@[0].of() + @[1].of()", "@[1] = Sm(70)"),
    "handle_list": ("", "[shared Pt]", "made_shared(r)", "@[0].x", "@[0] = shared Pt(70)"),
    "function": ("", "func() -> Int", "adder(r)", "@()", "@ = adder(70)"),
}
# (A list, a map or a set that is given on its own is lent, not read by
# value: the callee sees what is written in it, manual 6.4.)
ORDER_LENT = [k for k, v in ORDER_KINDS.items() if v[1].startswith(("[", "Map[", "Set[")) and
              not v[1].endswith("?") and "; " not in v[1]]
ORDER_HEAD = """import atomic
object Pt {
    var x: Int
    var y: Int
    init(x: Int) {
        self.x = x
        self.y = 0
    }
}
object Part {
    var xs: [Int]
    init(r: Int) { self.xs = [r, r + 1, r + 2] }
}
enum Res { None, Many([Int]) }
enum Tree { Leaf([Int]), Node(Tree, Int) }
interface Kind {
    readonly func of() -> Int
    func set()
}
object Sm impl Kind {
    var xs: [Int]
    init(r: Int) { self.xs = [r] }
    readonly func of() -> Int { return self.xs[0] }
    func set() { self.xs[0] = 70 }
}
object Lg impl Kind {
    var xs: [Int]
    var name: String
    @PADF
    init(r: Int) {
        self.xs = [r]
        self.name = "large {r}"
        @PADI
    }
    readonly func of() -> Int { return self.xs[0] * 2 + self.name.len() * 0 + self.p3 }
    func set() {
        self.xs[0] = 70
        self.p3 = 5
    }
}
func made_map(r: Int) -> Map[Int, Int] {
    var m = Map[Int, Int]()
    m.put(0, r)
    return m
}
func text_map(r: Int) -> Map[String, String] {
    var m = Map[String, String]()
    m.put("k", "value {r}")
    return m
}
func list_map(r: Int) -> Map[Int, [Int]] {
    var m = Map[Int, [Int]]()
    m.put(0, [r])
    return m
}
func made_set(r: Int) -> Set[Int] {
    var s = Set[Int]()
    s.add(r)
    return s
}
func made_boxes(r: Int) -> [Box[Pt]] {
    var bs: [Box[Pt]] = []
    bs.push(Box[Pt](Pt(r)))
    return bs
}
func made_shared(r: Int) -> [shared Pt] {
    var hs: [shared Pt] = []
    hs.push(shared Pt(r))
    return hs
}
func adder(n: Int) -> func() -> Int {
    return func() -> Int { return n }
}
func first(v: [Int]?) -> Int {
    if v != null { return v[0] }
    return 0
}
func second(v: (Int, [Int])) -> Int {
    val (a, b) = v.copy()
    return b[0] + a * 0
}
func res_of(v: Res) -> Int {
    match v {
        Res.Many(xs) -> { return xs[0] }
        Res.None -> { return 0 }
    }
}
func tree_of(v: Tree) -> Int {
    match v {
        Tree.Leaf(xs) -> { return xs[0] }
        Tree.Node(t, n) -> { return tree_of(t) + n }
    }
}
""".replace("@PADF", "\n    ".join("var %s: Int" % p for p in PAD)).replace(
    "@PADI", "\n        ".join("self.%s = 0" % p for p in PAD))
# What the callee does between the write and its read: `run()` starts the
# task that calls write() and says so with `told()`.
ORDER_WAYS = {
    "lock": ("val m = Mutex[Int](0)", "m.lock().set(1)", "while m.lock().get() == 0 {}"),
    "rwlock": ("val m = RWLock[Int](0)", "m.write().set(1)", "while m.read().get() == 0 {}"),
    "rwlock_write": ("val m = RWLock[Int](0)", "m.write().set(1)",
                     "var seen = 0\n    while seen == 0 { seen = m.write().get() }"),
    "atomic": ("val m = AtomicInt.new(0)", "m.set(1)", "while m.get() == 0 {}"),
    "atomic_add": ("val m = AtomicInt.new(0)", "sink(m.add(1))", "while m.add(0) == 0 {}"),
    "called": ("val m = Mutex[Int](0)\nfunc deeper() { while m.lock().get() == 0 {} }\nfunc deep() { deeper() }",
               "m.lock().set(1)", "deep()"),
    "function_value": ("val m = Mutex[Int](0)\nvar f: func() -> Void = func() { while m.lock().get() == 0 {} }",
                       "m.lock().set(1)", "f()"),
    "interface": ("val m = Mutex[Int](0)\ninterface Gate { readonly func pass() }\n"
                  "object Latch impl Gate {\n    var n: Int\n    init() { self.n = 0 }\n"
                  "    readonly func pass() { while m.lock().get() == 0 {} }\n}\nval g: Gate = Latch()",
                  "m.lock().set(1)", "g.pass()"),
    # The task the callee waits for wrote nothing: it was let on by the one
    # that did, with a lock.
    "handed_on": ("val m = Mutex[Int](0)\nval c = Channel[Int](1)\n"
                  "func relay() {\n    while m.lock().get() == 0 {}\n    c.send(1)\n}",
                  "m.lock().set(1)", 'spawn("relay") { relay() }\n    sink(c.recv())'),
    "drop_block": ("val m = Mutex[Int](0)\nobject Last {\n    var n: Int\n    init() { self.n = 1 }\n"
                   "    drop { while m.lock().get() == 0 {} }\n}\nfunc ends() { val l = Last()\n    sink(l.n) }",
                   "m.lock().set(1)", "ends()"),
}
# given: (declarations, global that is lent, its value of `r`, type of the
# parameter, how `@` is read from the parameter, where the write goes)
ORDER_GIVEN = {
    "held": ("object Wide {\n    var r: Int\n    var v: @T\n    init(r: Int) {\n        self.r = r\n"
             "        self.v = @V\n    }\n    readonly func total() -> Int { return @R(self.v) * 10 + self.r }\n}\n"
             "var w = Wide(3)\n", "w", "Wide", "v.total()", "w.v", "w.r += 100"),
    "field": ("object Wide {\n    var r: Int\n    var v: @T\n    init(r: Int) {\n        self.r = r\n"
              "        self.v = @V\n    }\n    readonly func total() -> Int { return @R(self.v) * 10 + self.r }\n}\n"
              "object Top {\n    var ws: [Wide]\n    init() { self.ws = [Wide(1), Wide(3)] }\n}\n"
              "var top = Top()\nobject Num {\n    var r: Int\n    init() { self.r = 0 }\n}\nvar w = Num()\n",
              "top.ws[1]", "Wide", "v.total()", "top.ws[1].v", "top.ws[1].r += 100"),
    "alone": ("object Num {\n    var r: Int\n    init() { self.r = 0 }\n}\nvar w = Num()\n"
              "func make(r: Int) -> @T { return @V }\nvar u: @T = make(3)\n",
              "u", "@T", "@R(v)", "u", "w.r += 100"),
    "implementor": ("interface Shape {\n    readonly func total() -> Int\n    func put()\n}\n"
                    "object Num {\n    var r: Int\n    init() { self.r = 0 }\n}\nvar w = Num()\n"
                    "object Dot impl Shape {\n    var n: Int\n    init(n: Int) { self.n = n }\n"
                    "    readonly func total() -> Int { return self.n }\n    func put() {}\n}\n"
                    "object Wide impl Shape {\n    var r: Int\n    var v: @T\n    init(r: Int) {\n        self.r = r\n"
                    "        self.v = @V\n    }\n    readonly func total() -> Int { return @R(self.v) * 10 + self.r }\n"
                    "    func put() {\n        self.r += 100\n        @W(self.v)\n    }\n}\n"
                    "var ss: [Shape] = [Dot(1), Wide(3)]\nval dot: Shape = Dot(2)\n",
                    "ss[1]", "Shape", "v.total()", None, "w.r += 1"),
}

# (an implementor kept behind a pointer, and one in a variable)
ORDER_GIVEN["implementor_large"] = tuple(
    part.replace("    var v: @T\n", "    var v: @T\n" + "".join("    var %s: Int\n" % p for p in PAD))
        .replace("        self.v = @V\n", "        self.v = @V\n" + "".join("        self.%s = 0\n" % p for p in PAD))
    if part else part for part in ORDER_GIVEN["implementor"])
for size in ("", "_large"):
    g = ORDER_GIVEN["implementor" + size]
    ORDER_GIVEN["variable" + size] = (g[0].replace("val dot: Shape = Dot(2)", "var one: Shape = Wide(3)"), "one") + g[2:]


def order_program(kind, given, way, late=False):
    before, typ, made, read, write = ORDER_KINDS[kind]
    decls, lent, ptype, total, place, number = ORDER_GIVEN[given]
    glob, told, waits = ORDER_WAYS[way]
    if place is None:
        # (the element is changed where it is, by a method)
        body = "    %s.put()\n" % lent
        decls = decls.replace("@W(self.v)", write.replace("@", "self.v"))
    else:
        body = "    %s\n    %s\n" % (number, write.replace("@", place))

    def fill(text):
        for name in ("self.v", "v"):
            text = text.replace("@R(%s)" % name, "(%s)" % read.replace("@", name))
        return text.replace("@T", typ).replace("@V", made)

    out = ORDER_HEAD + before + fill(decls) + "func sink(n: Int) {}\n" + glob + "\n"
    out += "func write() {\n%s}\n" % body
    out += "func run() {\n    spawn(\"writer\") {\n        write()\n        %s\n    }\n}\n" % told
    out += "func reads(v: %s) -> Int { return %s }\n" % (fill(ptype), fill(total))
    if late:
        out += "func waits() -> Int {\n    run()\n    %s\n    return 0\n}\n" % waits
        out += "func two(v: %s, n: Int) -> Int { return %s + n }\n" % (fill(ptype), fill(total))
        call = "two(%s, waits())" % lent
    else:
        out += "func go(v: %s) -> Int {\n    run()\n    %s\n    return %s\n}\n" % (fill(ptype), waits, fill(total))
        call = "go(%s)" % lent
    out += "func main() {\n    println(\"direct {reads(%s)}\")\n    println(\"callee {%s}\")\n" % (lent, call)
    out += "    println(\"end\")\n}\n"
    return out


def order_cells():
    for name, (text, prints) in ORDER_PROGRAMS.items():
        yield name, text, "prints"
    for given in ORDER_GIVEN:
        for kind in ORDER_KINDS:
            if given == "alone" and kind in ORDER_LENT:
                continue
            yield "order_lock_%s_%s" % (given, kind), order_program(kind, given, "lock"), "run"
    for way in ORDER_WAYS:
        for given in ORDER_GIVEN:
            for kind in (("list", "box", "map", "ifaces") if not given.endswith("_large") else ("list", "ifaces")):
                if given == "alone" and kind in ORDER_LENT:
                    continue
                if way != "lock":
                    yield "order_%s_%s_%s" % (way, given, kind), order_program(kind, given, way), "run"
                yield "order_%s_later_%s_%s" % (way, given, kind), order_program(kind, given, way, True), "run"


# What a lock guards is shared by everybody who holds the lock, a call that
# was given it by value included: setting it stops nothing (#3029). The
# callee reads the numbers as they were and what the lock guards as it is.
LOCKS = {
    "mutex": ("var k: Mutex[Int]", "self.k = Mutex[Int](r)", "self.k.lock().get()", "w.k.lock().set(70)"),
    "rwlock": ("var k: RWLock[Int]", "self.k = RWLock[Int](r)", "self.k.read().get()", "w.k.write().set(70)"),
    "mutex_in_element": ("var ks: [Lk]", "self.ks = []\n        self.ks.push(Lk(r))",
                         "self.ks[0].k.lock().get()", "w.ks[0].k.lock().set(70)"),
}


def lock_cells():
    for name, (field, init, read, write) in LOCKS.items():
        yield "lock_%s" % name, """object Lk {
    var k: Mutex[Int]
    init(r: Int) { self.k = Mutex[Int](r) }
}
object Wide {
    var r: Int
    var xs: [Int]
    %s
    init(r: Int) {
        self.r = r
        self.xs = [r]
        %s
    }
    readonly func total() -> Int { return %s * 10 + self.r }
}
var w = Wide(3)
func read(v: Wide, f: func() -> Void) -> Int {
    f()
    return v.total()
}
func main() {
    println("direct {w.total()}")
    val got = read(w, func() {
        w.r += 100
        %s
    })
    println("callee {got}")
    println("end")
}
""" % (field, init, read, write), "shared"


def cells():
    for name in GAPS:
        if name in CLOSED:
            yield "around_%s" % name, gap_program(name), "stop"
        else:
            yield "gap_%s_issue_%d" % (name, GAPS[name][0]), gap_program(name), "gap"
    for name in GAP_PROGRAMS:
        if name in CLOSED:
            yield "around_%s" % name, gap_program(name), "stop"
        else:
            yield "gap_%s_issue_%d" % (name, GAP_PROGRAMS[name][0]), gap_program(name), "gap"
    yield from task_cells()
    yield from lock_cells()
    yield from order_cells()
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
    # (last, so that a stride takes the same programs of the group above)
    yield from object_cells()


def run_cell(ironc, work, cell, valgrind, release):
    name, text, want = cell
    src = os.path.join(work, name + ".iron")
    exe = os.path.join(work, name + ".bin")
    with open(src, "w") as f:
        f.write(text)
    cmd = [ironc, "build", "--borrow-check=off", name + ".iron", "-o", name + ".bin"] + (["--release"] if release else [])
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
    if want == "prints":
        ok = r.returncode == 0 and r.stdout == ORDER_PROGRAMS[name][1]
        return name, ok, "prints what it must" if ok else (
            "must print\n%s\nand did this (exit %d):\n%s%s" % (
                ORDER_PROGRAMS[name][1], r.returncode, r.stdout, r.stderr))
    if want == "gap":
        ok = (r.returncode == 0 and len(out) == 3 and out[0].startswith("direct ") and
              out[1].startswith("callee ") and out[1] != "callee " + out[0][len("direct "):] and
              out[2] == "end")
        what = "reads the mix (known gap)" if ok else (
            "is listed as a gap whose callee reads another value than the direct read, and did "
            "this (exit %d): if it now stops or reads the value as it was, move it out of GAPS "
            "and say so on its issue\n%s%s" % (r.returncode, r.stdout, r.stderr))
        return name, ok, what
    if want == "shared":
        ok = r.returncode == 0 and out == ["direct 33", "callee 703", "end"]
        return name, ok, "runs, the lock is shared" if ok else (
            "must run and read what the lock guards as it is now, and did this (exit %d):\n%s%s" % (
                r.returncode, r.stdout, r.stderr))
    if want in ("stop", "pin"):
        ok = (r.returncode != 0 and ((MESSAGE if want == "stop" else PIN_MESSAGE) in r.stderr or
                                    # (the end of a pool or a group is a destructor)
                                    (("task_pool_" in name or "task_group_" in name) and "cause: " + MESSAGE[6:] in r.stderr)) and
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
    few = [c for c in todo if c[0].startswith(("gap_", "around_", "way_", "selflend_", "task_", "lock_")) or
           c[2] == "prints"]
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
