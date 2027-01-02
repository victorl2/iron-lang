#!/usr/bin/env python3
"""A method of an interface value writes, or only seems to write, inside a
list the value owns while a call reads the value by value (#2878).

matrix.py builds one program for each cell. Here one program holds every
write (WRITES) in one method and runs the one its argument names, so a cell
costs a run and not a build. The value owns a list, a map, a set, a `Box`,
parts that own such, held by value, in lists, in an array of fixed size, in
a bounded vector, in an optional, in an enum, and interface values; it is
small or large, and kept in a global, an element of a list of interface
values, a field, an element of an array of fixed size, a field behind
`unwrap()` of a `Box` and a map that a loop goes over (#4346). `total()` reads
all of it, so a callee that reads anything else than the direct read before
the call is a mix whatever part it is in.

  run    the callee reads the value as it was at the call
  stop   `a value that is in use was changed`, nothing of the callee printed
  pin    `list changed while a pointer to one of its elements is in use`

The second group (OUTSIDE) gives a part of the value to a function of C
(`extern func`). What C writes is asked about by nobody, so the method asks
before it hands the part over (emit_fn_change_scan); a part that is not the
value's, or a number of the value itself, is given freely. It is built with
a C compiler (--cc; left out without one).

The third (UNASKED) writes inside an element of a list of interface values
where no method that changes the element is called: by a `var` parameter that
was given the list before the call, by a file that is read into a view taken
before the call, and by a readonly method through the pointer of a `Box`. The
hold of such an element recorded nothing, and the callee read a mix.

  writes.py IRONC WORKDIR [-j N] [--cc CLANG] [--valgrind]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

MESSAGES = {"stop": "iron: a value that is in use was changed",
            "pin": "iron: list changed while a pointer to one of its elements is in use"}

# (the statements of the method, what the program does)
WRITES = [
    ('self.xs.push(9)', 'run'),
    ('self.xs.set(0, 70)', 'stop'),
    ('self.xs.set_unchecked(0, 70)', 'stop'),
    ('val q = self.xs.pop()\nsink(q)', 'pin'),
    ('self.xs.insert(0, 70)', 'pin'),
    ('val q = self.xs.remove(0)\nsink(q)', 'pin'),
    ('self.xs.clear()', 'pin'),
    ('self.xs.reverse()', 'stop'),
    ('self.xs[0] = 70\nself.xs.sort()', 'stop'),
    ('self.xs.sort_by(func(x: Int) -> Int { return 0 - x })', 'stop'),
    ('val t = self.xs.take()\nsink(t.len())', 'pin'),
    ('self.xs.view_mut().fill(70)', 'stop'),
    ('val v = self.xs.spare(2)\nv[0] = 70\nself.xs.commit(1)', 'run'),
    ('self.xs = [70]', 'pin'),
    ('self.xs.push(9)\nself.xs[3] = 70\nsink(self.xs.pop())\nself.xs[0] = 70', 'pin'),
    ('refill(self.xs)', 'stop'),
    ('incr(self.xs[1])', 'stop'),
    ('swap2(self.xs[0], self.xs[1])', 'stop'),
    ('self.rr[0][0] = 70', 'stop'),
    ('self.rr[0].push(7)', 'stop'),
    ('self.rr[0] = [70]', 'stop'),
    ('self.rr.push([70])', 'run'),
    ('self.rr[1].sort()', 'stop'),
    ('refill(self.rr[0])', 'stop'),
    ('self.rr.reverse()', 'stop'),
    ('val q = self.rr.pop()\nsink(q.len())', 'pin'),
    ('self.nm[0] = "a much longer name than it was"', 'stop'),
    ('self.nm.push("x")', 'run'),
    ('self.nm.reverse()', 'stop'),
    ('self.m.put(0, 70)', 'pin'),
    ('self.m.put(9, 70)', 'pin'),
    ('self.m.remove(0)', 'pin'),
    ('self.m.remove(77)', 'pin'),
    ('self.m.clear()', 'pin'),
    ('self.m = Map[Int, Int]()', 'pin'),
    ('self.st.add(99)', 'pin'),
    ('self.st.add(3)', 'pin'),
    ('self.st.remove(3)', 'pin'),
    ('self.st.clear()', 'pin'),
    ('self.mb.get(0).unwrap().n = 70', 'stop'),
    ('self.mb.put(0, Box[Cell](Cell(70)))', 'pin'),
    ('self.b.unwrap().n = 70', 'stop'),
    ('self.b = Box[Cell](Cell(70))', 'pin'),
    ('self.bs[0].unwrap().n = 70', 'stop'),
    ('setcell(self.b.unwrap())', 'stop'),
    ('self.p.k = 70', 'run'),
    ('self.p.ys[0] = 70', 'stop'),
    ('self.p.fill()', 'stop'),
    ('self.p = Part(70)', 'pin'),
    ('setk(self.p)', 'run'),
    ('setys(self.p)', 'stop'),
    ('refill(self.p.ys)', 'stop'),
    ('self.ps[0].k = 70', 'stop'),
    ('self.ps[0].ys[0] = 70', 'stop'),
    ('self.ps[0].fill()', 'stop'),
    ('setk(self.ps[0])', 'stop'),
    ('self.ps.push(Part(7))', 'run'),
    ('self.ps[0] = Part(70)', 'stop'),
    ('self.ps.reverse()', 'stop'),
    ('self.ar[1].ys[0] = 70', 'stop'),
    ('self.ar[1].k = 70', 'run'),
    ('self.ar[1] = Part(70)', 'pin'),
    ('setys(self.ar[1])', 'stop'),
    ('self.bv[0].ys[0] = 70', 'stop'),
    ('self.bv.push(Part(70))', 'run'),
    ('self.bv[0].k = 70', 'run'),
    ('self.bv[0].fill()', 'stop'),
    ('sink(self.bv.pop().k)', 'pin'),
    ('self.bv.insert(0, Part(70))', 'run'),
    ('self.bv.clear()', 'pin'),
    ('self.bv.reverse()', 'run'),
    ('if self.o != null { self.o[0] = 70 }', 'stop'),
    ('self.o = [70, 70]', 'pin'),
    ('self.o = null', 'pin'),
    ('if self.op != null { self.op.ys[0] = 70 }', 'stop'),
    ('if self.op != null { self.op.k = 70 }', 'run'),
    ('self.pts[0].n = 70', 'stop'),
    ('self.pts.push(Cell(7))', 'run'),
    ('incr(self.pts[0].n)', 'stop'),
    ('self.pts[0] = Cell(70)', 'stop'),
    ('self.pts.reverse()', 'stop'),
    ('for c in self.pts { sink(c.n) }', 'run'),
    ('self.s.number()', 'run'),
    ('self.s.lists()', 'stop'),
    ('self.t.number()', 'run'),
    ('self.t.lists()', 'stop'),
    ('self.ss[0].lists()', 'stop'),
    ('self.ss[1].lists()', 'stop'),
    ('self.ss[0].number()', 'stop'),
    ('self.ss.push(Tiny(4))', 'run'),
    ('self.ss[0] = Tiny(70)', 'stop'),
    ('self.ss.reverse()', 'stop'),
    ('self.s = Tiny(70)', 'pin'),
    ('match self.en {\n    Mode.Off -> {}\n    Mode.On(l) -> { sink(l[0]) }\n}\nself.en = Mode.On([70])', 'pin'),
    ('self.cn = 70', 'run'),
    ('self.sneak()', 'stop'),
    ('self.viaself()', 'stop'),
    ('outer(self)', 'stop'),
    ('outer2(self)', 'stop'),
    ('self.deep[0][0][0] = 70', 'stop'),
    ('self.deep[0].push([7])', 'stop'),
    ('val v = self.xs.view_mut()\nvset(v)', 'stop'),
    ('setpk(Ptr.of(self.p))', 'run'),
    ('setpy(Ptr.of(self.p))', 'stop'),
    ('self.f()', 'run'),
    ('parallelset(self.xs)', 'stop'),
    ('self.xs.forEach(func(x: Int) { sink(x) })', 'run'),
    ('var q = self.ps[0].copy()\nq.fill()\nsink(q.k)', 'run'),
    ('var z = self.rr.copy()\nz[0][0] = 70', 'run'),
    ('var q = self.ps.get(0)\nq.fill()', 'run'),
    ('var c = self.p.copy()\nc.fill()', 'run'),
    ('var c = cp(self.xs)\nc[0] = 70', 'run'),
    ('var c = cpp(self.p)\nc.ys[0] = 70', 'run'),
    ('var c = self.xs.map(twice)\nc[0] = 70', 'run'),
    ('var c = self.xs.filter(func(x: Int) -> Bool { return x > 0 })\nc[0] = 70', 'run'),
    ('var c = self.xs[0..2]\nc[0] = 70', 'run'),
    ('var c = self.m.keys()\nc[0] = 70', 'run'),
    ('var c = self.m.values()\nc[0] = 70', 'run'),
    ('var c = self.st.values()\nc[0] = 70', 'run'),
    ('var c = self.xs.view().to_list()\nc[0] = 70', 'run'),
    ('self.rr.forEach(func(a: [Int]) { sink(a[0]) })', 'run'),
    ('self.ps.forEach(func(h: Part) { sink(h.ys[0]) })', 'run'),
    ('inco(self.on)', 'run'),
    ('ince(self.em)', 'run'),
    ('inct(self.tu)', 'run'),
    ('val v = self.xs.view()\nsink(v[0] + v.len())', 'run'),
    ('sink(vsum(self.xs))', 'run'),
    ('maybe(self.xs, 1)', 'run'),
    ('maybe(self.xs, 10)', 'stop'),
    # A native that changes its receiver in place.
    ('self.ts[0].update(2.0)', 'stop'),
    ('up(self.ts[0])', 'stop'),
    ('self.bt.unwrap().update(2.0)', 'stop'),
    ('self.tt.update(2.0)', 'run'),
    ('var c = self.ts.copy()\nc[0].update(2.0)', 'run'),
    ('sink(self.ts[0].elapsed_ms)\nif self.ts[0].done() { sink(1) }', 'run'),
]
WIDE = "\n".join("    var w%d: Int" % i for i in range(1, 14))
WI = "\n".join("        self.w%d = 0" % i for i in range(1, 14))


def program(large, place):
    arms = arms_of(WRITES)
    def inner(nm, w):
        return f"""object {nm} impl Inner {{
    var k: Int
    var zs: [Int]
{w}
    init(r: Int) {{
        self.k = r
        self.zs = [r]
{WI if w else ''}
    }}
    readonly func see() -> Int {{ return self.k + self.zs[0] * 10 }}
    func number() {{ self.k = 70 }}
    func lists() {{ self.zs[0] = 70 }}
}}
"""
    T = {"global": "g", "element": "shapes[1]", "field": "h.s", "array": "arr[0]",
         "box": "bh.unwrap().s", "map_loop": "s"}[place]
    D = {"global": "var g: Shape = Circle(3)","element": "var shapes: [Shape] = [Dot(4), Circle(3)]",
         "field": "var h = Holder()","array": "var arr: [Shape; 2] = [Circle(3), Dot(4)]",
         "box": "var bh = Box[Holder](Holder())", "map_loop": "var m = Map[Int, Shape]()"}[place]
    W = "m.get(1)" if place == "map_loop" else T      # where the value is changed
    first, last = ("    m.put(1, Circle(3))\n    for (k, s) in m {\n", "    }\n") if place == "map_loop" else ("", "")
    return f"""import time
interface Shape {{
    readonly func total() -> String
    func tally(n: Int)
}}
interface Inner {{
    readonly func see() -> Int
    func number()
    func lists()
}}
{inner('Big', WIDE)}{inner('Tiny', '')}
enum Mode {{ Off, On([Int]) }}
enum Mark {{ Off, On(Int) }}
object Cell {{
    var n: Int
    init(n: Int) {{ self.n = n }}
}}
object Part {{
    var k: Int
    var ys: [Int]
    init(r: Int) {{
        self.k = r
        self.ys = [r]
    }}
    func fill() {{ self.ys[0] = 70 }}
}}
object Circle impl Shape {{
    var cn: Int
    var xs: [Int]
    var rr: [[Int]]
    var nm: [String]
    var m: Map[Int, Int]
    var st: Set[Int]
    var mb: Map[Int, Box[Cell]]
    var b: Box[Cell]
    var bs: [Box[Cell]]
    var p: Part
    var ps: [Part]
    var ar: [Part; 2]
    var bv: [Part; <=3]
    var o: [Int]?
    var op: Part?
    var pts: [Cell]
    var s: Inner
    var t: Inner
    var ss: [Inner]
    var en: Mode
    var deep: [[[Int]]]
    var on: Int?
    var em: Mark
    var tu: (Int, Int)
    var ts: [Timer]
    var bt: Box[Timer]
    var tt: Timer
    var f: func() -> Void
{WIDE if large else ''}
    init(r: Int) {{
        self.cn = r
        self.xs = [r, r + 1, r + 2]
        self.rr = [[r], [r + 1, r]]
        self.nm = ["abc", "b"]
        self.m = Map[Int, Int]()
        self.m.put(0, r)
        self.st = Set[Int]()
        self.st.add(r)
        self.mb = Map[Int, Box[Cell]]()
        self.mb.put(0, Box[Cell](Cell(r)))
        self.b = Box[Cell](Cell(r))
        self.bs = [Box[Cell](Cell(r))]
        self.p = Part(r)
        self.ps = [Part(r), Part(r + 1)]
        self.ar = [Part(r), Part(r)]
        self.bv = [Part(r), Part(r + 1)]
        self.o = [r]
        self.op = Part(r)
        self.pts = [Cell(r), Cell(r + 1)]
        self.s = Big(r)
        self.t = Tiny(r)
        self.ss = [Big(r), Tiny(r)]
        self.en = Mode.On([r])
        self.deep = [[[r]]]
        self.f = nothing
        self.on = r
        self.em = Mark.On(r)
        self.tu = (r, r)
        self.ts = [Time.Timer(5.0)]
        self.bt = Box[Timer](Time.Timer(5.0))
        self.tt = Time.Timer(5.0)
{WI if large else ''}
    }}
    readonly func total() -> String {{
        var t = "{{self.cn}} xs"
        for x in self.xs {{ t = "{{t}},{{x}}" }}
        t = "{{t}} rr"
        for r in self.rr {{ for x in r {{ t = "{{t}},{{x}}" }} }}
        for s in self.nm {{ t = "{{t}},{{s}}" }}
        t = "{{t}} m{{self.m.len()}},{{self.m.get_or(0, 0 - 1)}} st{{self.st.len()}}{{self.st.has(3)}} b{{self.b.unwrap().n}}"
        t = "{{t}} mb{{self.mb.len()}}"
        if self.mb.has(0) {{ t = "{{t}},{{self.mb.get(0).unwrap().n}}" }}
        for x in self.bs {{ t = "{{t}},{{x.unwrap().n}}" }}
        t = "{{t}} p{{self.p.k}},{{self.p.ys[0]}} ps"
        for x in self.ps {{ t = "{{t}},{{x.k}}:{{x.ys[0]}}" }}
        for x in self.ar {{ t = "{{t}},{{x.k}}:{{x.ys[0]}}" }}
        t = "{{t}} bv"
        for x in self.bv {{ t = "{{t}},{{x.k}}:{{x.ys[0]}}" }}
        if self.o != null {{
            val q0 = self.o[0]
            t = "{{t}} o{{q0}}"
        }}
        if self.op != null {{ t = "{{t}} op{{self.op.k}},{{self.op.ys[0]}}" }}
        for x in self.pts {{ t = "{{t}},{{x.n}}" }}
        t = "{{t}} s{{self.s.see()}} t{{self.t.see()}} ss"
        for x in self.ss {{ t = "{{t}},{{x.see()}}" }}
        match self.en {{
            Mode.Off -> {{}}
            Mode.On(l) -> {{ t = "{{t}} en{{l.len()}},{{l[0]}}" }}
        }}
        for a in self.deep {{ for c in a {{ for x in c {{ t = "{{t}},{{x}}" }} }} }}
        if self.on != null {{ t = "{{t}} on{{self.on}}" }}
        match self.em {{
            Mark.Off -> {{}}
            Mark.On(n) -> {{ t = "{{t}} em{{n}}" }}
        }}
        val (ta, tb) = self.tu
        t = "{{t}} ts{{self.ts[0].elapsed_ms}},{{self.bt.unwrap().elapsed_ms}},{{self.tt.elapsed_ms}}"
        return "{{t}} tu{{ta}},{{tb}}"
    }}
    readonly func sneak() {{ self.b.unwrap().n = 70 }}
    func viaself() {{ self.xs[0] = 70 }}
    func tally(n: Int) {{
        self.cn += 100
{arms}    }}
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func total() -> String {{ return "dot" }}
    func tally(n: Int) {{}}
}}
object Holder {{
    var z: Int
    var s: Shape
    init() {{
        self.z = 0
        self.s = Circle(3)
    }}
}}
var seen = 0
func nothing() {{}}
func sink(n: Int) {{ seen += n }}
func refill(var l: [Int]) {{ l[0] = 70 }}
func incr(var n: Int) {{ n = 70 }}
func swap2(var a: Int, var b: Int) {{
    val t = a
    a = b
    b = t
}}
func setk(var p: Part) {{ p.k = 70 }}
func setys(var p: Part) {{ p.ys[0] = 70 }}
func setcell(q: *unchecked Cell) {{ q.n = 70 }}
func setpk(q: *unchecked Part) {{ q.k = 70 }}
func setpy(q: *unchecked Part) {{ q.ys[0] = 70 }}
func outer(var c: Circle) {{ c.xs[0] = 70 }}
func outer2(c: Circle) {{ c.b.unwrap().n = 70 }}
func vset(v: ViewMut[Int]) {{ v[0] = 70 }}
func parallelset(var l: [Int]) {{ for i in range(l.len()) {{ l[i] = 70 }} }}
func twice(x: Int) -> Int {{ return x * 2 }}
func cp(l: [Int]) -> [Int] {{ return l.copy() }}
func cpp(p: Part) -> Part {{ return p.copy() }}
func inco(var o: Int?) {{ o = 70 }}
func ince(var o: Mark) {{ o = Mark.On(70) }}
func inct(var o: (Int, Int)) {{ o = (70, 70) }}
func up(var t: Timer) {{ t.update(2.0) }}
func vsum(v: View[Int]) -> Int {{ return v[0] + v.len() }}
func maybe(var l: [Int], n: Int) {{ if n > 9 {{ l[0] = 70 }} }}
func through(s: Shape, f: func() -> Void) -> String {{
    f()
    return s.total()
}}
{D}
func main(args: [String]) {{
    val n = args[0].to_int().expect("n")
{first}    println("A {{{T}.total()}}")
    println("B {{through({T}, func() {{ {W}.tally(n) }})}}")
    println("C {{{W}.total()}}")
{last}}}
"""

# A part of the value given to C: (the statements, what the program does).
# The functions of C write 70 where they are told to, or only read.
OUTSIDE = [
    ("csetp(Ptr.of(self.xs[0]))", "stop"),
    ("csetp(Ptr.of(self.b.unwrap().n))", "stop"),
    ("by_var(self.xs)", "stop"),
    ("by_value(self.xs)", "stop"),
    ("number(self.xs[0])", "stop"),
    ("number_on(self.xs[0])", "stop"),
    ("val q = place(self.xs)\ncsetp(q)", "stop"),
    ("val q = number_place(self.xs[0])\ncsetp(q)", "stop"),
    ("val v = self.xs.view()\ncsetp(Ptr.of(v[0]))", "stop"),
    ("down(self.xs, 3)", "stop"),
    ("keep(self.xs)\ncsetp(gp)", "stop"),
    # A pointer that is put away first, and read out of where it was put.
    ("var l: [*unchecked Int] = []\nl.push(Ptr.of(self.xs[0]))\ncsetp(l[0])", "stop"),
    ("var l: [*unchecked Int] = [Ptr.of(gz)]\nl.insert(0, Ptr.of(self.xs[0]))\ncsetp(l[0])", "stop"),
    ("var l: [*unchecked Int] = [Ptr.of(gz)]\nl.set(0, Ptr.of(self.xs[0]))\ncsetp(l[0])", "stop"),
    ("var l: [*unchecked Int; <= 2] = []\nl.push(Ptr.of(self.xs[0]))\ncsetp(l[0])", "stop"),
    ("var m = Map[Int, *unchecked Int]()\nm.put(0, Ptr.of(self.xs[0]))\ncsetp(m.get(0))", "stop"),
    ("val ch = Channel[*unchecked Int](2)\nch.send(Ptr.of(self.xs[0]))\nval q = ch.recv()\nif q != null { csetp(q) }", "stop"),
    ("var l: [*unchecked Int] = []\naddp(l, Ptr.of(self.xs[0]))\ncsetp(l[0])", "stop"),
    ("gl.push(Ptr.of(self.xs[0]))\ncsetp(gl[gl.len() - 1])", "stop"),
    ("var t = Put()\nt.l.push(Ptr.of(self.xs[0]))\ncsetp(t.l[0])", "stop"),
    ("var t = Put()\nt.add(Ptr.of(self.xs[0]))\nt.go()", "stop"),
    ("self.p.hand()", "stop"),
    ("self.ps[0].hand()", "stop"),
    ("self.h.hand()", "stop"),
    # (C that only reads: nobody can tell, and it stops as before #2878.)
    ("sink(creadp(Ptr.of(self.xs[0])))", "stop"),
    # Nothing of the value reaches C.
    ("var c = self.xs.copy()\ncsetp(Ptr.of(c[0]))", "run"),
    ("csetp(Ptr.of(self.r))", "run"),
    ("csetp(Ptr.of(gz))", "run"),
    ("var l: [*unchecked Int] = []\nl.push(Ptr.of(gz))\ncsetp(l[0])", "run"),
    ("var l: [Int] = []\nl.push(self.xs[0])\ncsetp(Ptr.of(l[0]))", "run"),
    ("var l: [Int] = []\nfor x in self.xs { l.push(x) }\ncsetp(Ptr.of(l[0]))", "run"),
    ("self.p.k = 70\nset_k(self.p)", "run"),
    ("var c = self.xs.map(twice)\nc[0] = 70", "run"),
    ("self.rr.forEach(func(a: [Int]) { sink(a[0]) })", "run"),
    ("if self.r > 100000 { csetp(Ptr.of(self.xs[0])) }", "run"),
]
# The same where a function value of the program hands its parameter to C.
OUTSIDE_VALUES = [
    ("fv(self.xs)", "stop"),
    ("self.rr.forEach(func(a: [Int]) { csetp(Ptr.of(a[0])) })", "stop"),
    ("fv(other)", "run"),
]
NATIVE_C = """#include <stdint.h>
void csetp(int64_t *p) { p[0] = 70; }
int64_t creadp(int64_t *p) { return p[0]; }
"""


def arms_of(writes):
    return "".join("        if n == %d {\n            %s\n        }\n" % (i, w.replace("\n", "\n            "))
                   for i, (w, _) in enumerate(writes))


def target_of(place):
    return {"global": ("var g: Shape = Circle(3)", "g"),
            "element": ("var shapes: [Shape] = [Dot(4), Circle(3)]", "shapes[1]")}[place]


def outside_program(writes, values, large, place):
    decl, target = target_of(place)
    return f"""import channel
interface Shape {{
    readonly func total() -> Int
    func tally(n: Int)
}}
interface Hand {{
    readonly func see() -> Int
    func hand()
}}
extern func csetp(p: *unchecked Int)
extern func creadp(p: *unchecked Int) -> Int
object Cell {{
    var n: Int
    init(n: Int) {{ self.n = n }}
}}
object Part impl Hand {{
    var k: Int
    var ys: [Int]
{WIDE if large else ''}
    init(r: Int) {{
        self.k = r
        self.ys = [r]
{WI if large else ''}
    }}
    readonly func see() -> Int {{ return self.ys[0] }}
    func hand() {{ csetp(Ptr.of(self.ys[0])) }}
}}
object Bare impl Hand {{
    var k: Int
    init(r: Int) {{ self.k = r }}
    readonly func see() -> Int {{ return self.k }}
    func hand() {{ self.k = 70 }}
}}
object Circle impl Shape {{
    var r: Int
    var xs: [Int]
    var rr: [[Int]]
    var b: Box[Cell]
    var p: Part
    var ps: [Part]
    var h: Hand
{WIDE if large else ''}
    init(r: Int) {{
        self.r = r
        self.xs = [r, r + 1]
        self.rr = [[r]]
        self.b = Box[Cell](Cell(r))
        self.p = Part(r)
        self.ps = [Part(r)]
        self.h = Part(r)
{WI if large else ''}
    }}
    readonly func total() -> Int {{
        return self.r + self.xs[0] + self.rr[0][0] + self.b.unwrap().n + self.p.see() + self.ps[0].see() + self.h.see() + self.p.k
    }}
    func tally(n: Int) {{
        self.r += 100
{arms_of(writes)}    }}
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func total() -> Int {{ return self.n }}
    func tally(n: Int) {{}}
}}
var gz = 0
var gp: *unchecked Int = Ptr.of(gz)
var gl: [*unchecked Int] = []
object Put {{
    var l: [*unchecked Int]
    init() {{ self.l = [] }}
    func add(q: *unchecked Int) {{ self.l.push(q) }}
    func go() {{ csetp(self.l[0]) }}
}}
func addp(var l: [*unchecked Int], q: *unchecked Int) {{ l.push(q) }}
var other = [1, 2]
var seen = 0
func sink(n: Int) {{ seen += n }}
func twice(x: Int) -> Int {{ return x * 2 }}
func keep(l: [Int]) {{ gp = Ptr.of(l[0]) }}
func by_var(var l: [Int]) {{
    if l.len() > 1000 {{ l[0] = 1 }}
    csetp(Ptr.of(l[0]))
}}
func by_value(l: [Int]) {{ csetp(Ptr.of(l[0])) }}
func number(var n: Int) {{
    if n > 1000 {{ n = 1 }}
    csetp(Ptr.of(n))
}}
func number_on(var n: Int) {{ number(n) }}
func place(l: [Int]) -> *unchecked Int {{ return Ptr.of(l[0]) }}
func number_place(var n: Int) -> *unchecked Int {{
    if n > 1000 {{ n = 1 }}
    return Ptr.of(n)
}}
func down(l: [Int], n: Int) {{
    if n == 0 {{ csetp(Ptr.of(l[0])) }} else {{ down(l, n - 1) }}
}}
func set_k(var p: Part) {{ p.k = 71 }}
{"var fv: func([Int]) -> Void = by_value" if values else ""}
func through(s: Shape, f: func() -> Void) -> Int {{
    f()
    return s.total()
}}
{decl}
func main(args: [String]) {{
    val n = args[0].to_int().expect("n")
    println("A {{{target}.total()}}")
    println("B {{through({target}, func() {{ {target}.tally(n) }})}}")
    println("C {{{target}.total()}}")
}}
"""


# No method that changes the element is called: (the operation, want).
UNASKED = [
    ("given_before(%s)", "stop"),
    ("read_before(%s, args[1])", "stop"),
    ("through(%s, func() { %s.sneak() })", "stop"),
    ("through(%s, func() { %s.look() })", "run"),
]


def unasked_program(large, place):
    decl, target = target_of(place)
    calls = "".join("    if n == %d { println(\"B {%s}\") }\n" % (i, c.replace("%s", target))
                    for i, (c, _) in enumerate(UNASKED))
    return f"""interface Shape {{
    readonly func total() -> Int
    func outer() -> Int
    func outer_view(f: shared FileHandle) -> Int
    readonly func sneak()
    readonly func look()
}}
object Cell {{
    var n: Int
    init(n: Int) {{ self.n = n }}
}}
object Circle impl Shape {{
    var r: Int
    var xs: [Int]
    var u8: [UInt8]
    var b: Box[Cell]
{WIDE if large else ''}
    init(r: Int) {{
        self.r = r
        self.xs = [r, r + 1]
        self.u8 = [UInt8(3), UInt8(4)]
        self.b = Box[Cell](Cell(r))
{WI if large else ''}
    }}
    readonly func total() -> Int {{ return self.xs[0] + Int(self.u8[0]) * 7 + self.b.unwrap().n * 1000 + self.r }}
    func outer() -> Int {{
        self.r += 0
        return lend(self.xs)
    }}
    func outer_view(f: shared FileHandle) -> Int {{
        self.r += 0
        val v = self.u8.view_mut()
        return lend_view(f, v)
    }}
    readonly func sneak() {{ self.b.unwrap().n = 70 }}
    readonly func look() {{ seen += self.b.unwrap().n }}
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    readonly func total() -> Int {{ return self.n }}
    func outer() -> Int {{ return 0 }}
    func outer_view(f: shared FileHandle) -> Int {{ return 0 }}
    readonly func sneak() {{}}
    readonly func look() {{}}
}}
var seen = 0
func put(var l: [Int]) -> Int {{
    l[0] = 70
    return 0
}}
func with_number(s: Shape, n: Int) -> Int {{ return s.total() + n }}
{decl}
func lend(var l: [Int]) -> Int {{ return with_number({target}, put(l)) }}
func read_in(f: shared FileHandle, v: ViewMut[UInt8]) -> Int {{
    val n = f.read_into(v)
    return 0
}}
func lend_view(f: shared FileHandle, v: ViewMut[UInt8]) -> Int {{ return with_number({target}, read_in(f, v)) }}
func read_before(s: Shape, path: String) -> Int {{
    val f = FileHandle.open(path, OpenMode.Read).expect("open")
    return {target}.outer_view(f)
}}
func given_before(s: Shape) -> Int {{ return {target}.outer() }}
func through(s: Shape, f: func() -> Void) -> Int {{
    f()
    return s.total()
}}
func main(args: [String]) {{
    val n = args[0].to_int().expect("n")
    println("A {{{target}.total()}}")
{calls}    println("C {{{target}.total()}}")
}}
"""


def main():
    args, pos = sys.argv[1:], []
    jobs, cc, valgrind = 4, None, False
    while args:
        a = args.pop(0)
        if a == "-j":
            jobs = int(args.pop(0))
        elif a == "--cc":
            cc = args.pop(0)
        elif a == "--valgrind":
            valgrind = True
        else:
            pos.append(a)
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    programs = []                       # (name, text, writes, flags)
    for large in (False, True):
        size = "large" if large else "small"
        for place in ("global", "element", "field", "array", "box", "map_loop"):
            programs.append(("writes_%s_%s" % (size, place), program(large, place), WRITES, []))
        for place in ("global", "element"):
            programs.append(("unasked_%s_%s" % (size, place), unasked_program(large, place), UNASKED, []))
            if cc:
                link = ["-L" + work, "-lwritesoutside"]
                programs.append(("outside_%s_%s" % (size, place),
                                 outside_program(OUTSIDE, False, large, place), OUTSIDE, link))
                programs.append(("outside_values_%s_%s" % (size, place),
                                 outside_program(OUTSIDE_VALUES, True, large, place), OUTSIDE_VALUES, link))
    if cc:
        with open(os.path.join(work, "outside.c"), "w") as f:
            f.write(NATIVE_C)
        subprocess.run([cc, "-c", "outside.c", "-o", "outside.o"], cwd=work, check=True)
        lib = os.path.join(work, "libwritesoutside.a")
        if os.path.exists(lib):
            os.remove(lib)
        subprocess.run([os.path.join(os.path.dirname(cc), "llvm-ar") if os.path.exists(
            os.path.join(os.path.dirname(cc), "llvm-ar")) else "ar", "rcs", lib, "outside.o"], cwd=work, check=True)

    def build(p):
        name, text, _, flags = p
        with open(os.path.join(work, name + ".iron"), "w") as f:
            f.write(text)
        b = subprocess.run([ironc, "build", "--borrow-check=off", name + ".iron", "-o", name + ".bin"] + flags,
                           cwd=work, capture_output=True, text=True, timeout=900)
        return None if b.returncode == 0 else "%s does not build:\n%s%s" % (name, b.stdout, b.stderr)

    def run(cell):
        name, n, text, want = cell
        cmd = (["valgrind", "-q", "--error-exitcode=77"] if valgrind else []) + [
            os.path.join(work, name + ".bin"), str(n), os.path.join(work, name + ".iron")]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=900)
        out = r.stdout.splitlines()
        if want == "run":
            ok = r.returncode == 0 and len(out) == 3 and out[0][2:] == out[1][2:]
        else:
            ok = r.returncode not in (0, 77) and len(out) == 1 and MESSAGES[want] in r.stderr
        if valgrind and (r.returncode == 77 or "Invalid " in r.stderr):
            ok = False
        return None if ok else "%s, write %d must %s, and did this (exit %d):\n%s\n%s%s" % (
            name, n, want, r.returncode, text, r.stdout, r.stderr)

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        bad = [b for b in pool.map(build, programs) if b]
        cells = [] if bad else [(p[0], n, text, want) for p in programs for n, (text, want) in enumerate(p[2])]
        bad += [b for b in pool.map(run, cells) if b]
    for b in bad[:40]:
        print("FAIL", b)
    print("%d programs, %d runs: %d must run, %d failed%s" % (
        len(programs), len(cells), sum(1 for c in cells if c[3] == "run"), len(bad),
        "" if cc else " (no C compiler: nothing given to C)"))
    if not bad:
        print("lent_list_writes OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
