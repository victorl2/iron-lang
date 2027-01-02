#!/usr/bin/env python3
"""What a function of C writes into a value a running call reads (#4334).

A value that owns a list is given to a call by value, and while the call runs
a function of C is given something that leads to what the value owns. The
callee read the numbers of the value as they were at the call and the list as
C left it: `73` for a value that was `6` and is `173`. The call of the C
function now compares the blocks C could reach with what they held before.

The cells are kinds of value (HOLDERS) by ways C is given the memory (WAYS).
For each, a C function that writes must stop the program (a run of its own),
and the same one told to write nothing must let it run and the callee read
the value as it was (one run for all ways). Then programs of their own (SINGLE): long blocks, where not every call
compares all of it, memory the value does not own, a task, a parallel loop,
a call nested in another, and the callee as the one that calls C.

Usage: outside.py IRONC WORKDIR --cc CC [-j N] [--valgrind] [--part K/N]
--part runs every Nth run from the Kth on (the parts together are all of them).
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STOP = "a value that is in use was changed"
NATIVE_C = """#include <stdint.h>
#include <stdbool.h>
typedef struct { int64_t *p; int64_t n; } Buf;
typedef struct { Buf b; double x; } Outer;
typedef struct { int64_t a; } Cell;
static int64_t *kept;
void cset(int64_t *p, bool w) { if (w) p[0] = 70; }
void csecond(int64_t *p, bool w) { if (w) p[1] = 70; }
void cset2(int64_t *q, int64_t *p, bool w) { q[0] = 1; if (w) p[0] = 70; }
void cbytes(uint8_t *p, bool w) { if (w) p[1] = 1; }
void cvoid(void *p, bool w) { if (w) *(int64_t *)p = 70; }
void cmaybe(void *p, bool w) { if (w && p) *(int64_t *)p = 70; }
void cbuf(Buf b, bool w) { if (w) b.p[0] = 70; }
void cbufp(Buf *b, bool w) { if (w) b->p[0] = 70; }
void cbufv(void *b, bool w) { if (w) ((Buf *)b)->p[0] = 70; }
void couter(Outer *b, bool w) { if (w) b->b.p[0] = 70; }
void ckeep(int64_t *p) { kept = p; }
void ckept(bool w) { if (w) kept[0] = 70; }
void cfive(int64_t *a, int64_t *b, int64_t *c, int64_t *d, int64_t *p, bool w) {
    a[0] = b[0] = c[0] = d[0] = 1;
    if (w) p[0] = 70;
}
int64_t cat(int64_t *p, int64_t i, bool w) { if (w) p[i] = 70; return p[0]; }
void cparts(void *p, bool w) { (void)p; (void)w; }
"""
EXTERNS = """extern func cset(p: *unchecked Int, w: Bool)
extern func csecond(p: *unchecked Int, w: Bool)
extern func cset2(q: *unchecked Int, p: *unchecked Int, w: Bool)
extern func cbytes(p: *unchecked UInt8, w: Bool)
extern func cvoid(p: *unchecked Void, w: Bool)
extern func cmaybe(p: ?*unchecked Void, w: Bool)
extern func cbuf(b: Buf, w: Bool)
extern func cbufp(b: *unchecked Buf, w: Bool)
extern func cbufv(b: *unchecked Void, w: Bool)
extern func couter(b: *unchecked Outer, w: Bool)
extern func ckeep(p: *unchecked Int)
extern func ckept(w: Bool)
extern func cfive(a: *unchecked Int, b: *unchecked Int, c: *unchecked Int, d: *unchecked Int, p: *unchecked Int, w: Bool)
extern func cat(p: *unchecked Int, i: Int, w: Bool) -> Int
"""
PRELUDE = EXTERNS + """object Buf {
    var p: *unchecked Int
    var n: Int
    init(p: *unchecked Int, n: Int) {
        self.p = p
        self.n = n
    }
}
object Outer {
    var b: Buf
    var x: Float
    init(b: Buf) {
        self.b = b
        self.x = 1.5
    }
}
object Cell {
    var a: Int
    init(a: Int) { self.a = a }
}
object Part {
    var k: Int
    var ys: [Int]
    init(r: Int) {
        self.k = r
        self.ys = [r, r + 1]
    }
}
object Circle impl Shape {
    var r: Int
    var xs: [Int]
@WIDE@
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1]
@WIDEINIT@
    }
    readonly func total() -> Int { return self.xs[0] + self.xs[1] + self.r }
}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func total() -> Int { return self.n }
}
interface Shape {
    readonly func total() -> Int
}
var zero = 0
func give(l: [Int], way: Int, w: Bool) {
@WAYS@}
"""
# What is done with the list `l` of two numbers.
WAYS = [
    "cset(Ptr.of(l[0]), w)",
    "cset(Ptr.of(l[1]), w)",
    "csecond(Ptr.of(l[0]), w)",
    "var q = 0\ncset2(Ptr.of(q), Ptr.of(l[0]), w)",
    "cbytes(Ptr.cast[UInt8](Ptr.of(l[0])), w)",
    "cvoid(Ptr.cast[Void](Ptr.of(l[0])), w)",
    "cmaybe(Ptr.cast[Void](Ptr.of(l[0])), w)",
    "val v: *unchecked Void = Ptr.cast[Void](Ptr.of(l[0]))\ncvoid(v, w)",
    "cbuf(Buf(Ptr.of(l[0]), 2), w)",
    "val b = Buf(Ptr.of(l[0]), 2)\ncbuf(b, w)",
    "var b = Buf(Ptr.of(l[0]), 2)\ncbufp(Ptr.of(b), w)",
    "var b = Outer(Buf(Ptr.of(l[0]), 2))\ncouter(Ptr.of(b), w)",
    "val f: func(*unchecked Int, Bool) -> Void = cset\nf(Ptr.of(l[0]), w)",
    "val v = l.view()\ncset(Ptr.of(v[0]), w)",
    "[1].forEach(func(i: Int) { cset(Ptr.of(l[0]), w) })",
    "var a = 0\ncfive(Ptr.of(a), Ptr.of(a), Ptr.of(a), Ptr.of(a), Ptr.of(l[0]), w)",
    "ckeep(Ptr.of(l[0]))\nckept(w)",
    "if w { zero += cat(Ptr.of(l[0]), 0, w) } else { zero += cat(Ptr.of(l[0]), 0, w) * 0 }",
]
# A kind of value: its declaration, the type it is lent as, the expression
# that lends it, the list of numbers in it, the number beside the list, the
# sum the callee makes of `s`.
HOLDERS = {
    "object": ("var g = Circle(3)", "Circle", "g", "g.xs", "g.r += 100", "s.total()"),
    "object_field": ("""object World {
    var c: Circle
    init() { self.c = Circle(3) }
}
var g = World()""", "World", "g", "g.c.xs", "g.c.r += 100", "s.c.total()"),
    "element": ("var g = [Circle(1), Circle(3)]", "Circle", "g[1]", "g[1].xs", "g[1].r += 100", "s.total()"),
    "fixed_array": ("var g: [Circle; 2] = [Circle(1), Circle(3)]", "[Circle; 2]", "g", "g[1].xs", "g[1].r += 100",
                    "s[1].total()"),
    "bounded": ("var g: [Circle; <=3] = [Circle(1), Circle(3)]", "[Circle; <=3]", "g", "g[1].xs", "g[1].r += 100",
                "s[1].total()"),
    "enum": ("""enum Kind {
    Empty,
    Held(Int, [Int])
}
object World {
    var r: Int
    var k: Kind
    init() {
        self.r = 3
        self.k = Kind.Held(0, [3, 4])
    }
}
var g = World()""", "World", "g", "hand_in(g.k, way, w)", "g.r += 100", "sum_of(s.k) + s.r"),
    "optional": ("var g: Circle? = Circle(3)", "Circle?", "g", "hand_in(g, way, w)", "", "sum_of(s)"),
    "inner_list": ("""object Rows {
    var r: Int
    var rows: [[Int]]
    init(r: Int) {
        self.r = r
        self.rows = [[1], [r, r + 1]]
    }
}
var g = Rows(3)""", "Rows", "g", "g.rows[1]", "g.r += 100", "s.rows[1][0] + s.rows[1][1] + s.r"),
    "parts": ("""object Parts {
    var r: Int
    var ps: [Part]
    init(r: Int) {
        self.r = r
        self.ps = [Part(1), Part(r)]
    }
}
var g = Parts(3)""", "Parts", "g", "g.ps[1].ys", "g.r += 100", "s.ps[1].ys[0] + s.ps[1].ys[1] + s.r"),
    "columns": ("""object Tick {
    var a: Int
    var ys: [Int]
    init(r: Int) {
        self.a = r
        self.ys = [r, r + 1]
    }
}
object Ticks {
    var r: Int
    var ts: [Tick, layout: soa]
    init(r: Int) {
        self.r = r
        self.ts = [Tick(1), Tick(r)]
    }
}
var g = Ticks(3)""", "Ticks", "g", "g.ts[1].ys", "g.r += 100", "s.ts[1].ys[0] + s.ts[1].ys[1] + s.r"),
    "box": ("""object Boxed {
    var r: Int
    var b: Box[Part]
    init(r: Int) {
        self.r = r
        self.b = Box[Part](Part(r))
    }
}
var g = Boxed(3)""", "Boxed", "g", "g.b.unwrap().ys", "g.r += 100", "s.b.unwrap().ys[0] + s.b.unwrap().ys[1] + s.r"),
    "interface": ("var g: Shape = Circle(3)", "Shape", "g", "list_of(g)", "", "s.total()"),
    "interface_element": ("var g: [Shape] = [Dot(1), Circle(3)]", "Shape", "g[1]", "list_of(g[1])", "", "s.total()"),
    "interface_field": ("""object World {
    var c: Shape
    init() { self.c = Circle(3) }
}
var g = World()""", "World", "g", "list_of(g.c)", "", "s.c.total()"),
}
# An array whose elements own lists, and an enum that does, is copied for a call that may write one
# (#3098): C then writes what the callee does not read, and nothing stops.
COPIED = ("fixed_array", "bounded", "enum")
# The list in a value whose parts have no name of their own, given to C,
# and the sum of the value.
PARTS = {
    "enum": """func hand_in(k: Kind, way: Int, w: Bool) {
    match k {
        Kind.Held(n, l) -> { give(l, way, w) }
        Kind.Empty -> {}
    }
}
func sum_of(k: Kind) -> Int {
    match k {
        Kind.Held(n, l) -> { return l[0] + l[1] + n }
        Kind.Empty -> { return 0 }
    }
}""",
    "optional": """func hand_in(c: Circle?, way: Int, w: Bool) { if c != null { give(c.xs, way, w) } }
func sum_of(c: Circle?) -> Int {
    if c != null { return c.total() }
    return 0
}""",
}
WIDE = "".join("    var w%d: Int\n" % i for i in range(20))
WIDEINIT = "".join("        self.w%d = 0\n" % i for i in range(20))


def indent(text, n):
    return "".join(" " * n + l + "\n" for l in text.split("\n"))


def program(holder, large):
    decl, typ, lend, lst, bump, total = HOLDERS[holder]
    ways = "".join("    if way == %d {\n%s    }\n" % (i, indent(w, 8)) for i, w in enumerate(WAYS))
    text = PRELUDE.replace("@WAYS@", ways).replace("@WIDE@", WIDE if large else "").replace(
        "@WIDEINIT@", WIDEINIT if large else "")
    given = lst if lst.startswith("hand_in(") else "give(%s, way, w)" % lst
    if "list_of(" in lst:
        # (an interface value gives its list to a method of its own)
        given = lst.replace("list_of(", "").rstrip(")") + ".hand(way, w)"
        text = text.replace("interface Shape {\n", "interface Shape {\n    func hand(way: Int, w: Bool)\n")
        text = text.replace("    readonly func total() -> Int { return self.xs[0]", "    func hand(way: Int, w: Bool) {\n"
                            "        self.r += 100\n        give(self.xs, way, w)\n    }\n"
                            "    readonly func total() -> Int { return self.xs[0]")
        text = text.replace("    readonly func total() -> Int { return self.n }",
                            "    func hand(way: Int, w: Bool) {}\n    readonly func total() -> Int { return self.n }")
    if holder in PARTS:
        decl += "\n" + PARTS[holder]
    # (the calls that write nothing run one after the other, and each adds to
    # the number beside the list)
    grown = "" if holder == "optional" else " - 100 * way"
    return text + f"""{decl}
func under(way: Int, w: Bool) {{
{indent(bump, 4) if bump else ""}    {given}
}}
func through(s: {typ}, f: func() -> Void) -> Int {{
    f()
    return {total}
}}
func main(args: [String]) {{
    if args.len() == 0 {{
        for way in range({len(WAYS)}) {{ println("callee {{through({lend}, func() {{ under(way, false) }}){grown}}}") }}
        return
    }}
    val way = args[0].to_int().expect("way")
    println("callee {{through({lend}, func() {{ under(way, true) }})}}")
}}
"""


SINGLE_HEAD = PRELUDE[:PRELUDE.index("object Cell {")] + """object Wide {
    var r: Int
    var xs: [Int]
    init(n: Int) {
        self.r = 3
        self.xs = []
        for i in range(n) { self.xs.push(i) }
    }
}
func through(s: Wide, f: func() -> Void) -> Int {
    f()
    return s.r + s.xs[0]
}
var other = [1, 2, 3]
"""
# name: (the program, what it prints, or None when it stops)
SINGLE = {
    # Many calls on a long block: each is checked about the address.
    "long_each_read": ("""var g = Wide(5000)
func all() { for i in range(g.xs.len()) { cat(Ptr.of(g.xs[i]), 0, false) } }
func main() { println("{through(g, all)}") }
""", "3"),
    "long_each_write": ("""var g = Wide(5000)
func all() { for i in range(g.xs.len()) { cat(Ptr.of(g.xs[i]), 0, i == 4500) } }
func main() { println("{through(g, all)}") }
""", None),
    "long_first_calls_far": ("""var g = Wide(5000)
func far() { cat(Ptr.of(g.xs[0]), 4999, true) }
func main() { println("{through(g, far)}") }
""", None),
    # A write away from the address after many calls: at the end at the latest.
    "long_later_far": ("""var g = Wide(20000)
func far() {
    for i in range(40) { cat(Ptr.of(g.xs[0]), 1, false) }
    cat(Ptr.of(g.xs[0]), 19999, true)
}
func main() { println("{through(g, far)}") }
""", None),
    "kept_by_c": ("""var g = Wide(4)
func hand() {
    ckeep(Ptr.of(g.xs[0]))
    val n = 1
    if n == 1 { ckept(true) }
}
func main() { println("{through(g, hand)}") }
""", None),
    # Memory that is not the value's.
    "another_list": ("""var g = Wide(4)
func hand() {
    cset(Ptr.of(other[0]), true)
    var own = g.xs.copy()
    cset(Ptr.of(own[0]), true)
    cset(Ptr.of(g.r), true)
}
func main() { println("{through(g, hand)} {other[0]} {g.r}") }
""", "3 70 70"),
    "before_and_after": ("""var g = Wide(4)
func main() {
    cset(Ptr.of(g.xs[0]), true)
    println("{through(g, func() {})}")
    cset(Ptr.of(g.xs[1]), true)
    println("{g.xs[1]}")
}
""", "73\n70"),
    "pushed_within_capacity": ("""var g = Wide(5)
func hand() {
    g.xs.push(9)
    cset(Ptr.of(g.xs[5]), true)
}
func main() { println("{through(g, hand)} {g.xs[5]}") }
""", "3 70"),
    "same_value_written": ("""var g = Wide(4)
func hand() {
    val p = Ptr.of(g.xs[0])
    cat(p, 0, false)
}
func main() { for i in range(3) { println("{through(g, hand)}") } }
""", "3\n3\n3"),
    # The callee itself gives its list to C.
    "callee_reads": ("""var g = Wide(4)
func sum(s: Wide) -> Int {
    var n = s.r
    for i in range(s.xs.len()) { n += cat(Ptr.of(s.xs[i]), 0, false) }
    return n
}
func main() { println("{sum(g)}") }
""", "9"),
    # The value lent on: both keeps record the same block.
    "nested": ("""var g = Wide(4)
func inner(s: Wide, n: Int) -> Int {
    if n == 0 { return through(s, func() { cat(Ptr.of(g.xs[0]), 0, false) }) }
    return inner(s, n - 1) + cat(Ptr.of(s.xs[1]), 0, false)
}
func main() {
    println("{inner(g, 5)}")
    cset(Ptr.of(g.xs[0]), true)
    println("{inner(g, 5)}")
}
""", "8\n78"),
    "nested_write": ("""var g = Wide(4)
func inner(s: Wide, n: Int) -> Int {
    if n == 0 { return through(s, func() { cat(Ptr.of(g.xs[0]), 2, true) }) }
    return inner(s, n - 1) + cat(Ptr.of(s.xs[1]), 0, false)
}
func main() { println("{inner(g, 5)}") }
""", None),
    # A call under which a task starts is given lists of its own (#3098).
    "task_write": ("""var g = Wide(4)
func hand() {
    val h = spawn("w") { cat(Ptr.of(g.xs[0]), 1, true) }
    await h
}
func main() { println("{through(g, hand)}") }
""", "3"),
    "task_read": ("""var g = Wide(4)
func hand() {
    val h = spawn("w") { cat(Ptr.of(g.xs[0]), 1, false) }
    await h
}
func main() { println("{through(g, hand)}") }
""", "3"),
    "parallel_write": ("""var g = Wide(64)
func turn(i: Int, w: Bool) { cat(Ptr.of(g.xs[i]), 0, w) }
func hand() { for i in range(64) parallel { turn(i, i == 40) } }
func main() { println("{through(g, hand)}") }
""", "3"),
    "parallel_read": ("""var g = Wide(64)
func turn(i: Int) { cat(Ptr.of(g.xs[i]), 0, false) }
func hand() { for i in range(64) parallel { turn(i) } }
func main() { println("{through(g, hand)}") }
""", "3"),
    # What only reads leaves every recorded byte as it is, whatever the value
    # owns: pins, loops, copies and lending on between two calls of C that
    # are given all of it (`cparts` is given the list of parts).
    "reads_between": ("""threadsafe interface Shape {
    readonly func total() -> Int
}
object Small impl Shape {
    var n: [Int]
    init(n: Int) { self.n = [n] }
    readonly func total() -> Int { return self.n[0] }
}
enum Kind {
    Empty,
    Held(Int, [Int])
}
object Full {
    var k: Int
    var name: String
    var ys: [Int]
    var rows: [[Int]]
    var m: Map[Int, [Int]]
    var t: Set[Int]
    var b: Box[Small]
    var h: Shape
    var hs: [Shape]
    var e: Kind
    var o: Small?
    var f: shared Small
    var v: [Int; <=4]
    var a: AtomicInt
    var q: Mutex[Int]
    init(r: Int) {
        self.k = r
        self.name = "a name that is too long for the value {r}"
        self.ys = [r, r + 1]
        self.rows = [[r], [r]]
        self.m = Map[Int, [Int]]()
        self.m.put(1, [r])
        self.t = Set[Int]()
        self.t.add(r)
        self.b = Box[Small](Small(r))
        self.h = Small(r)
        self.hs = [Small(r), Small(r)]
        self.e = Kind.Held(r, [r])
        self.o = Small(r)
        self.f = shared Small(r)
        self.v = [r, r]
        self.a = AtomicInt.new(r)
        self.q = Mutex[Int](r)
    }
    readonly func sum() -> Int {
        var n = self.k + self.name.len()
        for y in self.ys { n += y }
        for row in self.rows { for y in row { n += y } }
        for (key, l) in self.m { n += key + l[0] }
        if self.m.has(1) { n += self.m.get(1)[0] }
        for x in self.t { n += x }
        n += self.b.unwrap().total() + self.h.total() + shape(self.h)
        for h in self.hs { n += h.total() }
        for h in self.hs { n += shape(h) }
        match self.e {
            Kind.Held(x, l) -> { n += x + l[0] }
            Kind.Empty -> {}
        }
        if self.o != null { n += self.o.total() }
        n += self.f.total()
        for x in self.v { n += x }
        self.a.add(1)
        n += self.a.get() * 0
        {
            val held = self.q.lock()
            held.set(held.get() + 1)
        }
        val c = self.rows.copy()
        return n + c[0][0] + self.ys.map(func(y: Int) -> Int { return y * 2 }).sum()
    }
}
object Whole {
    var r: Int
    var ps: [Full]
    init(r: Int) {
        self.r = r
        self.ps = [Full(r), Full(r)]
    }
}
func shape(s: Shape) -> Int { return s.total() }
func full(p: Full) -> Int { return p.sum() }
func cread(s: Whole) {
    cvoid(Ptr.cast[Void](Ptr.of(s.ps[0])), false)
    cparts(Ptr.of(s.ps[1]), false)
}
func callee(s: Whole) -> Int {
    var n = s.r
    for turn in range(3) {
        cread(s)
        for p in s.ps { n += p.sum() }
        cread(s)
        for i in range(s.ps.len()) { n += full(s.ps[i]) + s.ps[i].sum() }
        cread(s)
    }
    return n
}
var g = Whole(3)
func main() {
    val before = (g.ps[0].sum() + g.ps[1].sum()) * 9 + 3
    println("{callee(g) == before} {callee(g) == before}")
}
""", "true true"),
    # A pointer whose type does not say that it leads to the list.
    "hidden_through_function": ("""var g = Wide(4)
func send(p: *unchecked Void) { cbufv(p, true) }
func hand() {
    var b = Buf(Ptr.of(g.xs[0]), 1)
    send(Ptr.cast[Void](Ptr.of(b)))
}
func main() { println("{through(g, hand)}") }
""", None),
    "hidden_in_global": ("""var g = Wide(4)
var b = Buf(Ptr.of(other[0]), 1)
var user: *unchecked Void = Ptr.cast[Void](Ptr.of(b))
func hand() {
    b.p = Ptr.of(g.xs[0])
    cbufv(user, true)
}
func main() { println("{through(g, hand)}") }
""", None),
    "hidden_elsewhere": ("""var g = Wide(4)
func send(p: *unchecked Void) { cbufv(p, true) }
func hand() {
    var b = Buf(Ptr.of(other[0]), 1)
    send(Ptr.cast[Void](Ptr.of(b)))
}
func main() { println("{through(g, hand)} {other[0]}") }
""", "3 70"),
    # Lent on in a loop: one copy for all the turns, and the write in the
    # last one, far from the address, is seen.
    "nested_loop_far": ("""var g = Wide(20000)
func one(s: Wide, i: Int) -> Int { return s.r + cat(Ptr.of(s.xs[i]), 15000, i == 50) * 0 }
func all(s: Wide) -> Int {
    var n = 0
    for i in range(51) { n += one(s, i) }
    return n
}
func main() { println("{all(g)}") }
""", None),
    "nested_loop_read": ("""var g = Wide(20000)
func one(s: Wide, i: Int) -> Int { return s.r + cat(Ptr.of(s.xs[i]), 15000, false) * 0 }
func all(s: Wide) -> Int {
    var n = 0
    for i in range(200) { n += one(s, i) }
    return n
}
func main() { println("{all(g)}") }
""", "600"),
    "later_argument": ("""var g = Wide(4)
func two(s: Wide, n: Int) -> Int { return s.r + s.xs[0] + n }
func main() { println("{two(g, cat(Ptr.of(g.xs[0]), 0, true))}") }
""", None),
}

# A value with a `nocopy` part is not copied for a call under which a task
# starts: C writes in the task, or in a turn of a loop, what another thread
# lent. Arguments: where it is called (0: no task), and whether it writes.
TOLD = """nocopy object Circle {
    var r: Int
    var xs: [Int]
    init(r: Int) {
        self.r = r
        self.xs = [r, r + 1]
    }
}
object World {
    var r: Int
    var s: Box[Circle]
    init() {
        self.r = 3
        self.s = Box[Circle](Circle(3))
    }
}
var g = World()
func through(s: World, f: func() -> Void) -> Int {
    f()
    return s.r + s.s.unwrap().xs[0]
}
func way0(w: Bool) { cat(Ptr.of(g.s.unwrap().xs[0]), 0, w) }
func way1(w: Bool) {
    val h = spawn("w") { way0(w) }
    await h
}
func boxed(w: Bool) { cbuf(Buf(Ptr.of(g.s.unwrap().xs[0]), 1), w) }
func way3(w: Bool) {
    val h = spawn("w") { boxed(w) }
    await h
}
func way4(w: Bool) { for i in range(4) parallel { boxed(w and i == 2) } }
func way2(w: Bool) { for i in range(4) parallel { way0(w and i == 2) } }
func main(args: [String]) {
    val n = args[0].to_int().expect("n")
    val w = args[1] == "1"
    val t = through(g, func() {
        g.r += 100
        if n == 0 { way0(w) }
        if n == 1 { way1(w) }
        if n == 2 { way2(w) }
        if n == 3 { way3(w) }
        if n == 4 { way4(w) }
    })
    println("{t}")
}
"""


def main():
    args, pos = sys.argv[1:], []
    jobs, cc, valgrind, part, parts = 4, None, False, 0, 1
    while args:
        a = args.pop(0)
        if a == "-j":
            jobs = int(args.pop(0))
        elif a == "--cc":
            cc = args.pop(0)
        elif a == "--valgrind":
            valgrind = True
        elif a == "--part":
            part, parts = (int(n) for n in args.pop(0).split("/"))
        else:
            pos.append(a)
    if len(pos) != 2 or not cc:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    with open(os.path.join(work, "given.c"), "w") as f:
        f.write(NATIVE_C)
    subprocess.run([cc, "-c", "given.c", "-o", "given.o"], cwd=work, check=True)
    lib = os.path.join(work, "libgiven.a")
    if os.path.exists(lib):
        os.remove(lib)
    ar = os.path.join(os.path.dirname(cc), "llvm-ar")
    subprocess.run([ar if os.path.exists(ar) else "ar", "rcs", lib, "given.o"], cwd=work, check=True)
    programs, cells = [], []            # (name, text); (name, arguments, what it prints or None)
    for holder in HOLDERS:
        for large in (False, True) if "interface" in holder else (False,):
            name = "%s_%s" % (holder, "large" if large else "small")
            programs.append((name, program(holder, large)))
            total = "callee 10"
            cells.append((name, [], "\n".join([total] * len(WAYS))))
            for way in range(len(WAYS)):
                cells.append((name, [str(way)], total if holder in COPIED else None))
    for name, (text, want) in SINGLE.items():
        head = ("import atomic\n" + SINGLE_HEAD + "extern func cparts(p: *unchecked Full, w: Bool)\n"
                if name == "reads_between" else SINGLE_HEAD)
        programs.append((name, head + text))
        cells.append((name, [], want))
    programs.append(("told", SINGLE_HEAD.replace("func through(s: Wide", "func unused(s: Wide") + TOLD))
    for where in "01234":
        cells += [("told", [where, "1"], None), ("told", [where, "0"], "6")]
    cells = cells[part::parts]
    used = {c[0] for c in cells}
    programs = [p for p in programs if p[0] in used]

    def build(p):
        name, text = p
        with open(os.path.join(work, name + ".iron"), "w") as f:
            f.write(text)
        b = subprocess.run([ironc, "build", "--borrow-check=off", name + ".iron", "-o", name + ".bin", "-L" + work,
                            "-lgiven"], cwd=work, capture_output=True, text=True, timeout=900)
        return None if b.returncode == 0 else "%s does not build:\n%s%s" % (name, b.stdout[-3000:], b.stderr[-3000:])

    def run(cell):
        name, arguments, want = cell
        cmd = (["valgrind", "-q", "--error-exitcode=77"] if valgrind else []) + [
            os.path.join(work, name + ".bin")] + arguments
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
        if want is None:
            ok = r.returncode not in (0, 77) and r.stdout == "" and STOP in r.stderr and "function of C" in r.stderr
        else:
            ok = r.returncode == 0 and r.stdout == want + "\n"
        if "Invalid " in r.stderr or "uninitialised" in r.stderr:
            ok = False
        return None if ok else "%s %s must %s, and did this (exit %d):\n%s%s%s" % (
            name, " ".join(arguments), "stop" if want is None else "print " + repr(want), r.returncode,
            WAYS[int(arguments[0])] + "\n" if arguments else "", r.stdout, r.stderr[:1500])

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        bad = [b for b in pool.map(build, programs) if b]
        if not bad:
            bad = [b for b in pool.map(run, cells) if b]
    for b in bad[:40]:
        print("FAIL", b)
    print("%d programs, %d runs: %d must run, %d failed" % (
        len(programs), len(cells), sum(1 for c in cells if c[2] is not None), len(bad)))
    if not bad:
        print("lent_list_outside OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
