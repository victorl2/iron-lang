#!/usr/bin/env python3
"""More long loops of `main` before turns that do what they came to (#4030), with
the three twins of long_loop_matrix.py, which has the checks and the options.

The groups: in which order an assignment and a call ask for what they are made
of; loops over a map; functions that call themselves; arrays of a fixed length;
enums and `match`; drop and copy blocks; functions in fields and parameters.

Usage: long_loop_order_matrix.py IRONC [--jobs N] [--only REGEX] [--run]
"""
import sys

import long_loop_matrix

ORDER = long_loop_matrix.COUNTED + r"""
object Ix { var n: Int
    init() { self.n = 0 } }
var OX = Ix()
var XX = [[0], [0]]
var FF: [Int; 3] = [0, 0, 0]
var YS = [0, 1, 0]
func bx() -> Int { OX.n += 1
    return OX.n }
func by() -> Int { YS[0] += 1
    return YS[0] }
func bv(var q: Int) -> Int { q += 1
    return q }
object Mb { var xs: [Int]
    var i: Int
    init() { self.xs = [0, 0, 0]
        self.i = 0 }
    func nx() -> Int { self.i = (self.i + 1) % 3
        return self.i }
    func go() { self.xs[self.nx()] = self.i + self.xs[0] % 5 }
    func pu() { self.xs[self.i] = self.nx() } }
"""

ORDER2 = long_loop_matrix.COUNTED + r"""
object Ix { var n: Int
    init() { self.n = 0 } }
var OX = Ix()
var XX = [[0], [0]]
var FF: [Int; 3] = [0, 0, 0]
var YS = [0, 1, 0]
func bx() -> Int { OX.n += 1
    return OX.n }
func by() -> Int { YS[0] += 1
    return YS[0] }
func bv(var q: Int) -> Int { q += 1
    return q }
object Mb { var xs: [Int]
    var i: Int
    init() { self.xs = [0, 0, 0]
        self.i = 0 }
    func nx() -> Int { self.i = (self.i + 1) % 3
        return self.i }
    func go() { self.xs[self.nx()] = self.i + self.xs[0] % 5 }
    func pu() { self.xs[self.i] = self.nx() } }

func at0() -> Int { return YS[0] }
func clr() -> Int { XX[N].clear()
    return 4 }
func pshx() -> Int { XX[N].push(5)
    return 0 }
func wal() -> Int { AL[0].t = 1
    return 1 }
func sam(k: Int) -> Int { return k }
func q5() -> Int { QQ[1] = 5
    return 1 }
func q0() -> Int { QQ[0] = 5
    return 1 }
func a77() -> Int { AL[1].t = 77
    return 2 }
var QQ = [1, 1, 1]
func fy() -> Int { FF[0] += 1
    return 1 }
object Rw { var rows: [[Int]]
    var at: [Int]
    var n: Int
    init() { self.rows = [[0], [0]]
        self.at = [0, 1]
        self.n = 0 }
    func nx() -> Int { self.n = 1
        self.at[0] = 1
        return 1 } }
var RR = Rw()
"""

MAPS = long_loop_matrix.COUNTED + r"""
object Tot { var n: Int
    var a: Acc
    init() { self.n = 0
        self.a = Acc() }
    func all(m: Map[Int, Int]) { for (k, v) in m { self.n += v } }
    func alls(m: Map[Int, Int]) { for (k, v) in m { self.n += self.a.t + v
            self.a.t += 1 } }
    func two(m: Map[Int, Int], var o: Int) { for (k, v) in m { self.n += v
            o += k } }
    func twox(m: Map[Int, Int], var o: Int) { for (k, v) in m { self.n += v
            o *= 2 } } }
var TT = Tot()
func addp(var n: Int, m: Map[Int, Int]) { for (k, v) in m { n += v * k } }
func addg(var n: Int, m: Map[Int, Int]) { for (k, v) in m { n += v
        N *= 3 } }
val GSH = shared Acc()
"""

MAPS_1 = MAPS + r"""
func reg(k: Int) -> shared Acc { val h = shared Acc()
    MH.put(k % 4, h)
    return h }
"""

CALLS = long_loop_matrix.COUNTED + r"""
func hr2(k: Int) -> shared Acc { if k > 0 { return hr2(k - 1) }
    return GS }
func hr3(k: Int) -> shared Acc { if k <= 0 { return GS }
    val h = hr3(k - 1)
    h.add(k)
    return h }
func hrm(k: Int) -> shared Acc { if k <= 0 { return shared Acc() }
    val h = hrm(k - 1)
    h.add(k)
    return h }
func hrx(k: Int) -> shared Acc { if k <= 0 { return GS }
    if k == 2 { return GA }
    return hrx(k - 1) }
func hra(k: Int) -> shared Acc { if k <= 0 { return GS }
    return hrb(k - 1) }
func hrb(k: Int) -> shared Acc { if k <= 0 { return GS }
    return hra(k - 1) }
func rows(k: Int) -> [[Int]] { if k <= 0 { return [[1]] }
    var r = rows(k - 1)
    r.push([k, k * 2])
    return r }
func objs(k: Int) -> [Acc] { var r: [Acc] = []
    for j in range(k) { r.push(mk(j)) }
    return r }
"""

FIXED = long_loop_matrix.COUNTED + r"""
object Fx { var f: [Int; 4]
    init() { self.f = [1, 2, 3, 4] }
    func each() -> Int { var q = 0
        for x in self.f { self.f[3] = 50
            q = q * 3 + x }
        return q }
    func stage() -> Int { var q = 0
        self.f.forEach(func(x: Int) { self.f[3] = 50
            q = q * 3 + x })
        return q } }
var FX = Fx()
val FH = shared Fx()
func pv(var f: [Int; 4]) -> Int { var q = 0
    for x in f { f[3] = 50
        q = q * 3 + x }
    return q }
func pg(var f: [Int; 4]) -> Int { var q = 0
    for x in f { F4[3] = 50
        q = q * 3 + x }
    return q }
func pr(f: [Int; 4]) -> Int { var q = 0
    for x in f { F4[3] = 50
        q = q * 3 + x }
    return q }
func vw(v: View[Int]) -> Int { var q = 0
    for x in v { F4[3] = 50
        q = q * 3 + x }
    return q }
func set4(x: Int) -> Int { F4[3] = 50
    return x }
"""

ENUMS = long_loop_matrix.COUNTED + r"""
enum Col { Red, Green, Blue }
enum Num { One = 1, Five = 5, Ten = 10 }
enum Opt { Non, Som(Int) }
object Cf { var c: Col
    var n: Int
    init(k: Int) { self.c = Col.Red
        self.n = k
        if k % 2 == 0 { self.c = Col.Blue } }
    func step() { match self.c { 
            Col.Red -> { self.c = Col.Green }
            Col.Green -> { self.c = Col.Blue }
            else -> { self.c = Col.Red } }
        self.n += 1 }
    readonly func num() -> Int { match self.c { 
            Col.Red -> { return 1 }
            Col.Green -> { return 20 }
            Col.Blue -> { return 300 } } } }
var CV = Col.Green
var CF = Cf(3)
val CH = shared Cf(4)
var CL: [Cf] = [Cf(1), Cf(2), Cf(3)]
func col(k: Int) -> Col { if k % 3 == 0 { return Col.Red }
    if k % 3 == 1 { return Col.Green }
    return Col.Blue }
func num(c: Col) -> Int { match c { 
        Col.Red -> { return 1 }
        Col.Green -> { return 20 }
        else -> { return 300 } } }
func setc(var c: Col, k: Int) { c = col(k) }
"""

ENUMS_1 = ENUMS + r"""
func ct(k: Int) -> (Col, Int) { return (col(k), k) }
"""

BLOCKS = long_loop_matrix.COUNTED + r"""
var ENDS = 1
object D { var n: Int
    init(k: Int) { self.n = k }
    init twice(k: Int) { self.n = k * 2 }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    readonly func get2() -> Int { return self.n * 2 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object C { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 } }
object CC { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009
        self.n += 100 } }
object B { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
nocopy object ND { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object HD { val h: shared Acc
    init(h: shared Acc) { self.h = h }
    drop { self.h.t = (self.h.t * 3 + 1) % 1009 } }
object LD { var xs: [Int]
    init(k: Int) { self.xs = [k, k] }
    drop { ENDS = (ENDS * 3 + self.xs.sum()) % 1009 } }
object DD { var d: D
    init(k: Int) { self.d = D(k) }
    drop { ENDS = (ENDS * 3 + self.d.n) % 1009 } }
object NB { var d: D
    init(k: Int) { self.d = D(k) } }
func sd(d: D, k: Int) -> Int { return d.n + k }
func sdw(d: D, k: Int) -> Int { ENDS = (ENDS + 1) % 1009
    return d.n + k + ENDS }
func snd(d: ND, k: Int) -> Int { return d.n + k }
func chd(var d: D, k: Int) { d.n = d.n + k }
func use(k: Int) -> Int { val d = D(k)
    if k % 3 == 0 { return d.n + ENDS }
    val e = D(k + 1)
    if k % 3 == 1 { return ENDS * 2 + e.n }
    return ENDS }
func mkd(k: Int) -> D { return D(k) }
func mkd2(k: Int) -> D { var d = D(k)
    d.add(1)
    return d }
val DG = D(5)
val CG = C(5)
"""

BLOCKS2 = long_loop_matrix.COUNTED + r"""
var ENDS = 1
object D { var n: Int
    init(k: Int) { self.n = k }
    init twice(k: Int) { self.n = k * 2 }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    readonly func get2() -> Int { return self.n * 2 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object C { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 } }
object CC { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009
        self.n += 100 } }
object B { var n: Int
    init(k: Int) { self.n = k }
    copy { ENDS = (ENDS * 5 + self.n) % 1009 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
nocopy object ND { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 91 }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object HD { val h: shared Acc
    init(h: shared Acc) { self.h = h }
    drop { self.h.t = (self.h.t * 3 + 1) % 1009 } }
object LD { var xs: [Int]
    init(k: Int) { self.xs = [k, k] }
    drop { ENDS = (ENDS * 3 + self.xs.sum()) % 1009 } }
object DD { var d: D
    init(k: Int) { self.d = D(k) }
    drop { ENDS = (ENDS * 3 + self.d.n) % 1009 } }
object NB { var d: D
    init(k: Int) { self.d = D(k) } }
func sd(d: D, k: Int) -> Int { return d.n + k }
func sdw(d: D, k: Int) -> Int { ENDS = (ENDS + 1) % 1009
    return d.n + k + ENDS }
func snd(d: ND, k: Int) -> Int { return d.n + k }
func chd(var d: D, k: Int) { d.n = d.n + k }
func use(k: Int) -> Int { val d = D(k)
    if k % 3 == 0 { return d.n + ENDS }
    val e = D(k + 1)
    if k % 3 == 1 { return ENDS * 2 + e.n }
    return ENDS }
func mkd(k: Int) -> D { return D(k) }
func mkd2(k: Int) -> D { var d = D(k)
    d.add(1)
    return d }
val DG = D(5)
val CG = C(5)

var MSD: Map[Int, shared D] = Map()
var MVD: Map[Int, D] = Map()
val LDG = [D(3), D(4)]
val NBG = NB(4)
func shn(d: shared D) -> Int { d.n += 1
    return d.n }
func keepit(d: shared D) { MSD.put(1, d) }
func mksd(k: Int) -> shared D { return shared D(k) }
func mksd2(k: Int) -> shared D { val d = shared D(k)
    d.add(1)
    return d }
func mk3(k: Int) -> D { return mkd2(k) }
func mk4(k: Int) -> D { val a = D(k % 5)
    if k % 2 == 0 { return a }
    val b = D(9)
    return b }
func mk5(k: Int) -> D { val a = D(k)
    val b = D(a.n + 1)
    return a }
func mkb(k: Int) -> B { return B(k) }
func mkb2(k: Int) -> B { val b = B(k)
    return b }
func mkb3(k: Int) -> C { val b = C(k)
    return b }
func mkg() -> D { return DG }
func mkp(d: D) -> D { return d }
func mkn2(k: Int) -> ND { var d = ND(k)
    d.add(1)
    return d }
func mkr(k: Int) -> D { if k <= 0 { return D(0) }
    var d = mkr(k - 1)
    d.add(k)
    return d }
object D2 { var n: Int
    init(k: Int) { self.n = k }
    static func of(k: Int) -> D2 { return D2(k + 1) }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
func lds(d: LD) -> Int { return d.xs.sum() }
object SE { var n: Int
    init(k: Int) { self.n = k }
    func go() -> Int { val e = D(self.n)
        self.n += 1
        return e.n + self.n }
    drop { ENDS = (ENDS * 3 + self.n) % 1009 } }
object DI { var n: Int
    init(k: Int) { self.n = k }
    drop { val e = D(self.n)
        ENDS = (ENDS * 3 + self.n) % 1009 } }
object GD[T] { var v: T
    init(v: T) { self.v = v }
    drop { ENDS = (ENDS * 3 + 1) % 1009 } }
"""

FUNCS = long_loop_matrix.KINDS + r"""
var W = 0
var G = 3
func tri(k: Int) -> Int { return k * 3 + 1 }
func wr(k: Int) -> Int { W += k
    return W }
func rd(k: Int) -> Int { return k + G }
func recu(k: Int) -> Int { if k <= 0 { return 0 }
    return recu(k - 1) + 2 }
func app(f: func(Int) -> Int, k: Int) -> Int { return f(k) }
func app2(f: func(Int) -> Int, k: Int) -> Int { return app(f, k) + f(1) }
object F2 { val f: func(Int, Int) -> Int
    var n: Int
    init(f: func(Int, Int) -> Int, n: Int) { self.f = f
        self.n = n }
    func go(k: Int) { self.n = self.f(self.n, k) % 997 } }
func addm(a: Int, b: Int) -> Int { return a * 3 + b }
object F3 { val f: func(Int) -> Int
    init() { self.f = dbl } }
object Tw { val f: func(Int) -> Int
    val g: func(Int) -> Int }
val GD = Fn(tri)
var GV = Fn(tri)
val HS = shared Fn(tri)
var MF: Map[Int, F2] = Map()
"""

# An index that is an element of a list, before an argument that writes it: the
# program reads it late for what the callee may change (#4083).
LATE = long_loop_matrix.COUNTED + r"""
object Ac { var n: Int
    init(k: Int) { self.n = k }
    func add(k: Int) { self.n = (self.n + k) % 1000 }
    readonly func get(k: Int) -> Int { return self.n + k } }
object Wr { var a: Ac
    init(k: Int) { self.a = Ac(k) } }
var AT = [0, 1]
var OS = [Ac(1), Ac(20)]
var HS = [shared Ac(1), shared Ac(20)]
var WS = [Wr(1), Wr(20)]
var RL = [[1], [20]]
func fl() -> Int { AT[0] = 1 - AT[0]
    return 1 }
func bya(a: Ac, k: Int) -> Int { return a.n + k }
func byh(a: shared Ac, k: Int) -> Int { return a.n + k }
func byl(a: [Int], k: Int) -> Int { return a[0] + k }
func bw(v: View[Int], k: Int) -> Int { return v[0] + k }
func ch(var a: Int, k: Int) { a = (a + k) % 1000 }
func chl(var a: [Int], k: Int) { a[0] = (a[0] + k) % 1000 }
"""

NAMED = long_loop_matrix.COUNTED + r"""
func a3(k: Int) -> Int { return k * 3 + 1 }
func neg(k: Int) -> Int { return -(k * 4 + 2) }
func inner(f: func(Int) -> Int, k: Int) -> Int { return f(k) }
func via(k: Int) -> Int { return inner(a3, k) }
func dbl(k: Int) -> Int { return k * 2 }
var F = dbl
func change(k: Int) -> Int { F = a3
    return k }
"""

SHAPES = {
    "order: idx f = v": (ORDER, "for k in range(3000) { XX[0][bump() % 1] = N % 7 }",
        "XX[0][0]", 3),
    "order: idx wrote": (ORDER, "var xs = [0, 0, 0]\nfor k in range(3000) { xs[bump() % 3] = N % 50 }",
        "xs[0]*10000+xs[1]*100+xs[2]", 494748),
    "order: idx wrote read xs": (ORDER, "var xs = [0, 0, 0]\nfor k in range(3000) { xs[bump() % 3] = (xs[N % 3] + k) % 100 }",
        "xs[0]*10000+xs[1]*100+xs[2]", 301),
    "order: idx f val g": (ORDER, "var xs = [0, 0, 0]\nfor k in range(3000) { xs[bump() % 3] = bump() % 50 }",
        "xs[0]*10000+xs[1]*100+xs[2]", 494745),
    "order: idx N val g": (ORDER, "var xs = [0, 0, 0]\nfor k in range(3000) { xs[N % 3] = bump() % 50 }",
        "xs[0]*10000+xs[1]*100+xs[2]", 4849),
    "order: idx fixed f val g": (ORDER, "for k in range(3000) { FF[bump() % 3] = bump() % 50 }",
        "FF[0]*10000+FF[1]*100+FF[2]", 494745),
    "order: idx fixed N val g": (ORDER, "for k in range(3000) { FF[N % 3] = bump() % 50 }",
        "FF[0]*10000+FF[1]*100+FF[2]", 4849),
    "order: field idx =": (ORDER, "for k in range(3000) { AL[bump() % 3].t = N % 50 }",
        "AL[0].t*10000+AL[1].t*100+AL[2].t", 494748),
    "order: field idx = g": (ORDER, "for k in range(3000) { AL[N % 3].t = bump() % 50 }",
        "AL[0].t*10000+AL[1].t*100+AL[2].t", 4849),
    "order: obj idx": (ORDER, "for k in range(3000) { AL[bump() % 3] = mk(N % 50) }",
        "AL[0].t*10000+AL[1].t*100+AL[2].t", 494748),
    "order: obj idx g": (ORDER, "for k in range(3000) { AL[N % 3] = mk(bump() % 50) }",
        "AL[0].t*10000+AL[1].t*100+AL[2].t", 4849),
    "order: row push f": (ORDER, "for k in range(3000) { N = 0\n    XX[N].push(bump() % 2) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: row push field": (ORDER, "for k in range(3000) { OX.n = 0\n    XX[OX.n].push(bx()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: row insert": (ORDER, "for k in range(3000) { N = 0\n    XX[N].insert(0, bump()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: row insert2": (ORDER, "for k in range(3000) { N = 0\n    XX[N].insert(N, bump()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: row insert3": (ORDER, "for k in range(3000) { N = 0\n    XX[0].insert(bump(), N) }",
        "XX[0].len()*10+XX[0][1]", 30011),
    "order: row remove": (ORDER, "for k in range(3000) { N = 0\n    XX[N].push(7)\n    val z = XX[N].remove(bump()) }",
        "XX[0].len()+XX[1].len()*10000", 10001),
    "order: row contains": (ORDER, "var c = 0\nfor k in range(3000) { N = 0\n    if XX[N].contains(bump() - 1) { c += 1 } }",
        "c", 3000),
    "order: map get_or": (ORDER, "var c = 0\nMS[0].put(1,5)\nfor k in range(3000) { N = 0\n    c += MS[N].get_or(bump(), 1) }",
        "c", 15000),
    "order: map get": (ORDER, "var c = 0\nMS[0].put(1,5)\nMS[1].put(1,6)\nfor k in range(3000) { N = 0\n    c += MS[N].get(bump()) }",
        "c", 15000),
    "order: map put": (ORDER, "for k in range(3000) { N = 0\n    MS[N].put(bump(), N) }",
        "MS[0].len()+MS[1].len()*100", 1),
    "order: map put v": (ORDER, "for k in range(3000) { N = 0\n    MS[0].put(N, bump()) }",
        "MS[0].len()*100+MS[0].get(0)", 101),
    "order: map remove": (ORDER, "MS[0].put(1,5)\nfor k in range(3000) { N = 0\n    MS[N].remove(bump()) }",
        "MS[0].len()+MS[1].len()*100", 0),
    "order: idx then method": (ORDER, "for k in range(3000) { N = 0\n    AL[N].add(bump()) }",
        "AL[0].t*1000+AL[1].t", 0),
    "order: idx then method2": (ORDER, "for k in range(3000) { N = 0\n    AL[bump()].add(N) }",
        "AL[0].t*1000+AL[1].t", 0),
    "order: slice f": (ORDER, "var c = 0\nXX[0].push(3)\nXX[1].push(9)\nfor k in range(3000) { N = 0\n    c += XX[N][0..bump()+1].sum() }",
        "c", 9000),
    "order: slice g": (ORDER, "var c = 0\nXX[0].push(3)\nXX[1].push(9)\nfor k in range(3000) { N = 0\n    c += XX[0][N..bump()+1].sum() }",
        "c", 9000),
    "order: slice h": (ORDER, "var c = 0\nXX[0].push(3)\nXX[1].push(9)\nfor k in range(3000) { N = 0\n    c += XX[0][bump()..N+1].sum() }",
        "c", 9000),
    "order: grid": (ORDER, "var g = [[0, 0], [0, 0]]\nfor k in range(3000) { N = 0\n    g[N][bump()] = N + 4 }",
        "g[0][0]*1000+g[0][1]*100+g[1][0]*10+g[1][1]", 400),
    "order: grid2": (ORDER, "var g = [[0, 0], [0, 0]]\nfor k in range(3000) { N = 0\n    g[bump()][N] = N + 4 }",
        "g[0][0]*1000+g[0][1]*100+g[1][0]*10+g[1][1]", 4),
    "order: grid rd": (ORDER, "var g = [[1, 2], [3, 4]]\nvar c = 0\nfor k in range(3000) { N = 0\n    c += g[N][bump()] }",
        "c", 6000),
    "order: grid rd2": (ORDER, "var g = [[1, 2], [3, 4]]\nvar c = 0\nfor k in range(3000) { N = 0\n    c += g[bump()][N] }",
        "c", 12000),
    "order: self nx": (ORDER, "val m = Mb()\nvar mm = Mb()\nfor k in range(3000) { mm.go() }",
        "mm.xs[0]*10000+mm.xs[1]*100+mm.xs[2]", 50304),
    "order: self pu": (ORDER, "var mm = Mb()\nfor k in range(3000) { mm.pu() }",
        "mm.xs[0]*10000+mm.xs[1]*100+mm.xs[2]", 102),
    "order: v elem idx by": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[0][by() - 1] = YS[0]\n    c += XX[0][0] }",
        "c", 0),
    "order: v elem idx by loc": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[by()] = YS[0]\n    c += q[1] }",
        "c", 0),
    "order: v expr idx by": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[by()] = YS[0] * 3 + 1\n    c += q[1] }",
        "c", 3000),
    "order: v fixed idx fy": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[fy()] = FF[0]\n    c += q[1] }",
        "c", 0),
    "order: v field idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[wal()] = AL[0].t\n    c += q[1] }",
        "c", 0),
    "order: v glob idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[bump()] = N\n    c += q[1] }",
        "c", 0),
    "order: v call idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[by()] = at0()\n    c += q[1] }",
        "c", 0),
    "order: v len idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { XX[0].clear()\n    q[pshx()] = XX[0].len()\n    c += q[0] }",
        "c", 0),
    "order: v sum idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nfor k in range(3000) { XX[0].clear()\n    q[pshx()] = XX[0].sum()\n    c += q[0] }",
        "c", 0),
    "order: v map idx": (ORDER2, "var c = 0\nvar q = [0, 0]\nGM.put(1, 0)\nfor k in range(3000) { GM.put(1, 0)\n    val f = func() -> Int { GM.put(1, 7)\n        return 1 }\n    q[f()] = GM.get(1)\n    c += q[1] }",
        "c", 0),
    "order: at0 push by": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[at0()].push(by()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: same(N) push": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[sam(N)].push(bump()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: N+0 push": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[N + 0].push(bump()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: -N push": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[-N].push(bump()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: RR push n": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    RR.rows[RR.n].push(RR.nx()) }",
        "RR.rows[0].len()+RR.rows[1].len()*10000", 13001),
    "order: bump push N": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[bump()].push(N) }",
        "XX[0].len()+XX[1].len()*10000+XX[1][5]", 30010002),
    "order: push clr": (ORDER2, "for k in range(3000) { XX[0].push(k)\n    XX[N].push(clr()) }",
        "XX[0].len()+XX[1].len()*10000+XX[0][0]", 10005),
    "order: insert clr": (ORDER2, "for k in range(3000) { XX[0].push(k)\n    XX[N].insert(0, clr()) }",
        "XX[0].len()+XX[1].len()*10000+XX[0][0]", 10005),
    "order: insert pshx": (ORDER2, "for k in range(3000) { XX[0].clear()\n    XX[N].insert(1, pshx()) }",
        "XX[0].len()+XX[1].len()*10000+XX[0][0]", 10007),
    "order: contains pshx": (ORDER2, "var c = 0\nfor k in range(3000) { XX[0].clear()\n    if XX[N].contains(pshx() + 5) { c += 1 } }",
        "c", 3000),
    "order: remove pshx": (ORDER2, "var c = 0\nfor k in range(3000) { XX[0].clear()\n    c += XX[N].remove(pshx()) }",
        "c", 15000),
    "order: name push": (ORDER2, "var q = [0]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q.push(bump()) }",
        "q.len()*10+q[1]", 30011),
    "order: += idx reads": (ORDER2, "var q = [1, 1, 1]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[bump()] += N * 2 % 7 }",
        "q[0]*1000000+q[1]", 1006001),
    "order: += idx by reads elem": (ORDER2, "var q = [1, 1, 1]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[by()] += YS[0] }",
        "q[0]*1000000+q[1]", 1003001),
    "order: += idx wr old": (ORDER2, "for k in range(3000) { QQ[q5()] += 2 }",
        "QQ[1]", 7),
    "order: += idx wr val": (ORDER2, "for k in range(3000) { QQ[0] = 0\n    QQ[q0()] += QQ[0] }",
        "QQ[1]", 15001),
    "order: *= idx": (ORDER2, "var q = [1, 1, 1]\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    q[bump()] = 3\n    N = 0\n    q[bump()] *= N + 1 }",
        "q[1]", 6),
    "order: obj= idx reads": (ORDER2, "for k in range(3000) { AL[1].t = k % 5\n    AL[a77()] = AL[1] }",
        "AL[2].t", 4),
    "order: obj.t += idx": (ORDER2, "for k in range(3000) { N = 0\n    AL[bump()].t += N }",
        "AL[1].t", 3000),
    "order: list= idx": (ORDER2, "var g = [[0, 1], [2, 3]]\nfor k in range(3000) { N = 0\n    g[bump()] = [N, 5] }",
        "g[1][0]*10+g[0][0]", 0),
    "order: fixed= idx": (ORDER2, "var g: [[Int; 2]; 2] = [[0, 1], [2, 3]]\nfor k in range(3000) { N = 0\n    g[bump()] = [N, 5] }",
        "g[1][0]*10+g[0][0]", 0),
    "order: fixed= idx2": (ORDER2, "var g: [[Int; 2]; 2] = [[0, 1], [2, 3]]\nvar h: [Int; 2] = [0, 0]\nfor k in range(3000) { h[0] = 0\n    val f = func() -> Int { h[0] = 9\n        return 1 }\n    g[f()] = h }",
        "g[1][0]*10+g[0][0]", 0),
    "order: stage2": (ORDER2, "var c = 0\nfor k in range(3000) { N = 0\n    c += XX[N].map(func(x: Int) -> Int { N += 1\n        return x + N }).sum() }",
        "c", 3000),
    "order: MS val": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    MS[N].put(YS[0], by())\n    c += MS[0].get(0) }",
        "c", 3000),
    "order: MO": (ORDER2, "for k in range(3000) { N = 0\n    MO.put(N, mk(bump())) }",
        "MO.len()*10+MO.get(0).t", 11),
    "order: calls": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    c += two(AL[YS[0]], by()) }",
        "c", 3000),
    "order: args": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    c += St.pl(YS[0]) + by() * YS[0] }",
        "c", 3000),
    "order: mm nested": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    c += XX[N][min(N, by())] + max(YS[0], by()) }",
        "c", 6000),
    "map: mod": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t + a * b) % 1000 } }",
        "t", 210),
    "map: mod keys": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for a in GM.keys() { t = (a + t) % 1000 } }",
        "t", 80),
    "map: mod start big": (MAPS, "var t = 5000\nGM.put(1,2)\nfor (a, b) in GM { t = (t + b) % 1000 }",
        "t", 2),
    "map: max if": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    var m = 0\n    for (a, b) in GM { if b > m { m = b } }\n    t = (t * 3 + m) % 1000 }",
        "t", 459),
    "map: min if": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    var m = 99\n    for (a, b) in GM { if m >= b { m = b } }\n    t = (t * 3 + m) % 1000 }",
        "t", 81),
    "map: max fn": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    var m = 0\n    for b in GM.values() { m = max(m, b * 2) }\n    t = (t * 3 + m) % 1000 }",
        "t", 918),
    "map: min fn": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    var m = 90\n    for b in GM.values() { m = min(b * 2, m) }\n    t = (t * 3 + m) % 1000 }",
        "t", 162),
    "map: plain sum": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = t + b }\n    t = t % 999 }",
        "t", 230),
    "map: xor": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t ^= b * 3 } }",
        "t", 3),
    "map: or": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    t = 0\n    for (a, b) in GM { t |= b * 3 } }",
        "t", 31),
    "map: and": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    t = 255\n    for (a, b) in GM { t &= b * 3 + 1 } }",
        "t", 0),
    "map: star": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    t = 1\n    for (a, b) in GM { t *= b * 2 + 1 } }",
        "t", 135135),
    "map: self field": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    TT.all(GM) }",
        "TT.n", 75155),
    "map: two hidden": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    TT.two(GM, N) }",
        "TT.n * 100000 + N", 7515530080),
    "map: two hidden, one": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    TT.two(GM, TT.n)\n    TT.n = TT.n % 1000 }",
        "TT.n", 235),
    "map: lent": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    addp(t, GM)\n    t = t % 1000 }",
        "t", 210),
    "map: lent global": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    addp(N, GM)\n    N = N % 1000 }",
        "N", 210),
    "map: lent field": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    addp(TT.a.t, GM)\n    TT.a.t = TT.a.t % 1000 }",
        "TT.a.t", 210),
    "map: lent elem": (MAPS, "var q = [1, 2]\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    addp(q[1], GM)\n    q[1] = q[1] % 1000 }",
        "q[1]", 212),
    "map: glob field": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { TT.a.t += b } }",
        "TT.a.t", 75155),
    "map: glob field top": (MAPS, "for k in range(40) { GM.put(k % 7, k) }\nfor a in GM.values() { G.t += 1 }",
        "G.t", 7),
    "map: handle field": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { GSH.t += b } }",
        "GSH.t", 75155),
    "map: values objects": (MAPS, "var t = 0\nfor k in range(3011) { MO.put(k % 5, mk(k % 100))\n    for a in MO.values() { t += a.t } }",
        "t", 742685),
    "map: values objects kv": (MAPS, "var t = 0\nfor k in range(3011) { MO.put(k % 5, mk(k % 100))\n    for (c, a) in MO { t = (t + a.t * c) % 1000 } }",
        "t", 380),
    "map: values handles": (MAPS, "var t = 0\nMH.put(1, GS)\nMH.put(2, GSH)\nGSH.t = 5\nfor k in range(3011) { GS.add(k)\n    for a in MH.values() { t = (t + a.t) % 1000 } }",
        "t", 275),
    "map: values objects max": (MAPS, "var t = 0\nfor k in range(3011) { MO.put(k % 5, mk(k % 100))\n    var m = 0\n    for (c, a) in MO { m = max(m, a.t) }\n    t = (t * 3 + m) % 1000 }",
        "t", 401),
    "map: made handle": (MAPS, "for k in range(3011) { val h = shared Acc()\n    h.add(k)\n    MH.put(k % 3, h) }",
        "MH.get(1).t", 10),
    "map: made handle after": (MAPS, "for k in range(3011) { val h = shared Acc()\n    MH.put(k % 3, h)\n    h.add(k) }",
        "MH.get(1).t", 10),
    "map: made handle two": (MAPS, "for k in range(3011) { val h = shared Acc()\n    MH.put(0, h)\n    MH.put(1, h)\n    MH.get(0).add(k)\n    h.add(1) }\nMH.get(0).add(5)",
        "MH.get(1).t", 16),
    "map: made handle get": (MAPS, "MH.put(0, shared Acc())\nvar t = 0\nfor k in range(3011) { val h = MH.get(0)\n    h.add(k)\n    t = (t * 3 + h.t) % 1000\n    if k % 7 == 0 { MH.put(0, shared Acc()) } }",
        "t", 636),
    "map: made handle in obj": (MAPS, "for k in range(3011) { val h = shared Acc()\n    MP.put(k % 3, Pr(h, k))\n    h.add(k) }",
        "MP.get(1).h.t * 10000 + MP.get(1).n", 103010),
    "map: made handle obj2": (MAPS, "for k in range(3011) { val h = shared Acc()\n    MP.put(0, Pr(h, k))\n    MP.put(1, Pr(h, 7))\n    h.add(k) }\nMP.get(0).h.add(1)",
        "MP.get(1).h.t", 11),
    "map: made handle then loop": (MAPS, "for k in range(3011) { MH.put(k % 3, shared Acc())\n    for j in range(3) { MH.get(k % 3).add(j) } }\nfor k in range(3011) { MH.get(k % 3).add(k) }",
        "MH.get(1).t + MH.get(2).t * 1000", 518525),
    "map: set": (MAPS, "var s: Set[Int] = Set()\nvar t = 0\nfor k in range(3011) { s.add(k % 9)\n    for x in s { t = (t + x) % 1000 } }",
        "t", 192),
    "map: int8": (MAPS, "var t: Int8 = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t += Int8(b) } }",
        "t", -109),
    "map: made handle fn": (MAPS_1, "var t = 0\nfor k in range(3011) { val h = reg(k)\n    h.add(k)\n    t = (t * 3 + MH.get(k % 4).t) % 1000 }",
        "t", 781),
    "calls: hrec": (CALLS, "var t = 0\nfor k in range(3011) { hrec(k % 4).add(1) }",
        "GS.t", 11),
    "calls: hr2": (CALLS, "var t = 0\nfor k in range(3011) { hr2(k % 4).add(1) }",
        "GS.t", 11),
    "calls: hr3": (CALLS, "var t = 0\nfor k in range(3011) { hr3(k % 4).add(1) }",
        "GS.t", 535),
    "calls: hrm": (CALLS, "var t = 0\nfor k in range(3011) { t = (t * 3 + hrm(k % 4).t) % 1000 }",
        "t", 142),
    "calls: hrm name": (CALLS, "var t = 0\nfor k in range(3011) { val h = hrm(k % 4)\n    h.add(1)\n    t = (t * 3 + h.t) % 1000 }",
        "t", 715),
    "calls: hra": (CALLS, "var t = 0\nfor k in range(3011) { hra(k % 4).add(1) }",
        "GS.t", 11),
    "calls: lrec": (CALLS, "var t = 0\nfor k in range(3011) { val hs = lrec(k % 4)\n    hs[0].add(1)\n    t = (t * 3 + hs.len()) % 1000 }",
        "t * 1000 + GS.t", 930011),
    "calls: rows": (CALLS, "var t = 0\nfor k in range(3011) { val hs = rows(k % 4)\n    for h in hs { t = (t * 3 + h.sum()) % 1000 } }",
        "t", 429),
    "calls: objs": (CALLS, "var t = 0\nfor k in range(3011) { val hs = objs(k % 4)\n    for h in hs { t = (t * 3 + h.t) % 1000 } }",
        "t", 721),
    "calls: push local": (CALLS, "var t = 0\nfor k in range(3011) { var hs: [shared Acc] = []\n    for j in range(3) { val h = shared Acc()\n        hs.push(h)\n        h.add(j + k) }\n    t = (t * 3 + hs[1].t + hs[2].t * hs.len()) % 1000 }",
        "t", 135),
    "calls: push named obj": (CALLS, "var t = 0\nfor k in range(3011) { var hs: [Acc] = []\n    var a = Acc()\n    for j in range(3) { a.add(j + k)\n        hs.push(a) }\n    a.add(1)\n    t = (t * 3 + hs[1].t + hs[2].t * a.t) % 1000 }",
        "t", 475),
    "calls: push named row": (CALLS, "var t = 0\nfor k in range(3011) { var hs: [[Int]] = []\n    var a = [k]\n    for j in range(3) { a.push(j)\n        hs.push(a.copy()) }\n    a.push(1)\n    t = (t * 3 + hs[1].sum() + hs[2].len() * a.len()) % 1000 }",
        "t", 814),
    "calls: push GS": (CALLS, "var t = 0\nfor k in range(3011) { var hs: [shared Acc] = []\n    hs.push(GS)\n    hs[0].add(k)\n    t = (t * 3 + GS.t) % 1000 }",
        "t", 894),
    "calls: list maps": (CALLS, "var t = 0\nfor k in range(3011) { MS[k % 2].put(k % 5, k % 100)\n    for m in MS { t = (t * 3 + m.len()) % 1000 } }",
        "t", 215),
    "calls: list maps get": (CALLS, "var t = 0\nfor k in range(3011) { MS[k % 2].put(1, k % 100)\n    MS[1 - k % 2].put(1, k % 10)\n    for m in MS { t = (t * 3 + m.get(1)) % 1000 } }",
        "t", 210),
    "calls: cube": (CALLS, "var t = 0\nvar g = [[[1, 2], [3]], [[4]]]\nfor k in range(3011) { g[0][1][0] = k % 9\n    for m in g { for x in m { t = (t * 3 + x.sum()) % 1000 } } }",
        "t", 121),
    "calls: stage fixed": (CALLS, "var t = 0\nfor k in range(3011) { t = (t * 3 + F4.map(func(x: Int) -> Int { F4[(x + 1) % 4] = (x + k) % 6\n        return x }).sum()) % 1000 }",
        "t", 83),
    "calls: stage fixed ro": (CALLS, "var t = 0\nfor k in range(3011) { F4[k % 4] = k % 50\n    t = (t * 3 + F4.map(func(x: Int) -> Int { return x * 2 }).sum()) % 1000 }",
        "t", 112),
    "calls: stage fixed top": (CALLS, "val r = F4.map(func(x: Int) -> Int { F4[3] = 50\n        return x })",
        "r.sum()", 10),
    "calls: filter fixed": (CALLS, "var t = 0\nfor k in range(3011) { t = (t * 3 + F4.filter(func(x: Int) -> Bool { F4[(x + 1) % 4] = (x + k) % 6\n        return x > 2 }).sum()) % 1000 }",
        "t", 700),
    "calls: reduce fixed": (CALLS, "var t = 0\nfor k in range(3011) { t = (t * 3 + F4.reduce(0, func(a: Int, x: Int) -> Int { F4[(x + 1) % 4] = (x + k) % 6\n        return a * 2 + x })) % 1000 }",
        "t", 172),
    "calls: forEach fixed": (CALLS, "var t = 0\nfor k in range(3011) { F4.forEach(func(x: Int) { F4[(x + 1) % 4] = (x + k) % 6\n        t = (t * 3 + x) % 1000 }) }",
        "t", 475),
    "calls: forEach fixed top": (CALLS, "var q = 0\nF4.forEach(func(x: Int) { F4[3] = 50\n    q += x })",
        "q", 10),
    "calls: forEach local top": (CALLS, "var q = 0\nvar f4: [Int; 4] = [1, 2, 3, 4]\nfor k in range(3011) { for x in f4 { f4[(x + 1) % 4] = (x + k) % 6\n    q = (q * 3 + x) % 1000 } }",
        "q", 475),
    "calls: view fixed": (CALLS, "val v = F4.view_mut()\nvar q = 0\nfor x in v { v[3] = 50\n    q += x }",
        "q", 56),
    "calls: view fixed long": (CALLS, "var q = 0\nfor k in range(3011) { val v = F4.view_mut()\n    for x in v { v[(x + 1) % 4] = (x + k) % 6\n        q = (q * 3 + x) % 1000 } }",
        "q", 545),
    "calls: view fixed ro": (CALLS, "var q = 0\nfor k in range(3011) { F4[k % 4] = k % 9\n    val v = F4.view()\n    for x in v { q = (q * 3 + x) % 1000 } }",
        "q", 744),
    "calls: view fixed ro w": (CALLS, "var q = 0\nfor k in range(3011) { val v = F4.view_mut()\n    for x in F4 { v[(x + 1) % 4] = (x + k) % 6\n        q = (q * 3 + x) % 1000 } }",
        "q", 475),
    "calls: casts": (CALLS, "var t: Int8 = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t += Int8(b) } }",
        "t", -109),
    "fixed: for global": (FIXED, "var q = 0\nfor x in F4 { F4[3] = 50\n    q = q * 3 + x }",
        "q", 58),
    "fixed: for global L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in F4 { F4[3] = 50\n        q = q * 3 + x }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: for field": (FIXED, "var q = 0\nfor x in FX.f { FX.f[3] = 50\n    q = q * 3 + x }",
        "q", 58),
    "fixed: for field L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in FX.f { FX.f[3] = 50\n        q = q * 3 + x }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: for handle": (FIXED, "var q = 0\nfor x in FH.f { FH.f[3] = 50\n    q = q * 3 + x }",
        "q", 58),
    "fixed: for handle L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in FH.f { FH.f[3] = 50\n        q = q * 3 + x }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: for local": (FIXED, "var q = 0\nvar g: [Int; 4] = [1, 2, 3, 4]\nfor x in g { g[3] = 50\n    q = q * 3 + x }",
        "q", 58),
    "fixed: for local L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    var g: [Int; 4] = [1, 2, 3, 4]\n    for x in g { g[3] = 50\n        q = q * 3 + x }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 968),
    "fixed: self.each": (FIXED, "",
        "FX.each()", 58),
    "fixed: self.each L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + FX.each()) % 1009 }",
        "GS.t", 179),
    "fixed: self.each h": (FIXED, "",
        "FH.each()", 58),
    "fixed: self.each h L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + FH.each()) % 1009 }",
        "GS.t", 179),
    "fixed: self.stage": (FIXED, "",
        "FX.stage()", 58),
    "fixed: self.stage L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + FX.stage()) % 1009 }",
        "GS.t", 179),
    "fixed: self.stage h": (FIXED, "",
        "FH.stage()", 58),
    "fixed: self.stage h L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + FH.stage()) % 1009 }",
        "GS.t", 179),
    "fixed: pv": (FIXED, "",
        "pv(F4)", 58),
    "fixed: pv L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + pv(F4)) % 1009 }",
        "GS.t", 179),
    "fixed: pv local": (FIXED, "var g: [Int; 4] = [1, 2, 3, 4]",
        "pv(g)", 58),
    "fixed: pv local L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var g: [Int; 4] = [1, 2, 3, 4]\n    GS.t = (GS.t * 5 + pv(g)) % 1009 }",
        "GS.t", 968),
    "fixed: pg": (FIXED, "",
        "pg(F4)", 58),
    "fixed: pg L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + pg(F4)) % 1009 }",
        "GS.t", 179),
    "fixed: pr": (FIXED, "",
        "pr(F4)", 58),
    "fixed: pr L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + pr(F4)) % 1009 }",
        "GS.t", 179),
    "fixed: vw": (FIXED, "",
        "vw(F4)", 104),
    "fixed: vw L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + vw(F4)) % 1009 }",
        "GS.t", 709),
    "fixed: vw2": (FIXED, "",
        "vw(F4.view())", 104),
    "fixed: vw2 L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + vw(F4.view())) % 1009 }",
        "GS.t", 709),
    "fixed: forEach global": (FIXED, "var q = 0\nF4.forEach(func(x: Int) { F4[3] = 50\n    q = q * 3 + x })",
        "q", 58),
    "fixed: forEach global L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    F4.forEach(func(x: Int) { F4[3] = 50\n        q = q * 3 + x })\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: forEach field": (FIXED, "var q = 0\nFX.f.forEach(func(x: Int) { FX.f[3] = 50\n    q = q * 3 + x })",
        "q", 58),
    "fixed: forEach field L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    FX.f.forEach(func(x: Int) { FX.f[3] = 50\n        q = q * 3 + x })\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: forEach handle": (FIXED, "var q = 0\nFH.f.forEach(func(x: Int) { FH.f[3] = 50\n    q = q * 3 + x })",
        "q", 58),
    "fixed: forEach handle L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    FH.f.forEach(func(x: Int) { FH.f[3] = 50\n        q = q * 3 + x })\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "fixed: map global": (FIXED, "val r = F4.map(func(x: Int) -> Int { F4[3] = 50\n    return x }).sum()",
        "r", 10),
    "fixed: map global L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    val r = F4.map(func(x: Int) -> Int { F4[3] = 50\n        return x }).sum()\n    GS.t = (GS.t * 5 + r) % 1009 }",
        "GS.t", 537),
    "fixed: map named": (FIXED, "",
        "F4.map(set4).sum()", 10),
    "fixed: map named L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    GS.t = (GS.t * 5 + F4.map(set4).sum()) % 1009 }",
        "GS.t", 537),
    "fixed: filter global": (FIXED, "val r = F4.filter(func(x: Int) -> Bool { F4[3] = 50\n    return x > 2 }).sum()",
        "r", 7),
    "fixed: filter global L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    val r = F4.filter(func(x: Int) -> Bool { F4[3] = 50\n        return x > 2 }).sum()\n    GS.t = (GS.t * 5 + r) % 1009 }",
        "GS.t", 501),
    "fixed: filter global2": (FIXED, "val r = F4.filter(func(x: Int) -> Bool { F4[x % 4] = 50\n    return x > 2 }).sum()",
        "r", 7),
    "fixed: filter global2 L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    val r = F4.filter(func(x: Int) -> Bool { F4[x % 4] = 50\n        return x > 2 }).sum()\n    GS.t = (GS.t * 5 + r) % 1009 }",
        "GS.t", 328),
    "fixed: reduce global": (FIXED, "val r = F4.reduce(0, func(a: Int, x: Int) -> Int { F4[3] = 50\n    return a * 3 + x })",
        "r", 58),
    "fixed: reduce global L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    val r = F4.reduce(0, func(a: Int, x: Int) -> Int { F4[3] = 50\n        return a * 3 + x })\n    GS.t = (GS.t * 5 + r) % 1009 }",
        "GS.t", 179),
    "fixed: reduce handle": (FIXED, "val r = FH.f.reduce(0, func(a: Int, x: Int) -> Int { FH.f[3] = 50\n    return a * 3 + x })",
        "r", 58),
    "fixed: reduce handle L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    val r = FH.f.reduce(0, func(a: Int, x: Int) -> Int { FH.f[3] = 50\n        return a * 3 + x })\n    GS.t = (GS.t * 5 + r) % 1009 }",
        "GS.t", 179),
    "fixed: nested for L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in F4 { for y in F4 { F4[3] = F4[3] + 1\n            q = (q * 3 + x + y) % 10007 } }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 31),
    "fixed: nested for2 L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in F4 { F4[3] = F4[3] + 1\n        for y in F4 { q = (q * 3 + x + y) % 10007 } }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 403),
    "fixed: two loops": (FIXED, "var q = 0\nfor x in F4 { F4[3] = F4[3] + 1\n    q = (q * 3 + x) % 10007 }\nfor y in F4 { q = (q * 3 + y) % 10007 }",
        "q", 4760),
    "fixed: two loops L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    for x in F4 { F4[3] = F4[3] + 1\n        q = (q * 3 + x) % 10007 }\n    for y in F4 { q = (q * 3 + y) % 10007 }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 167),
    "fixed: view then for": (FIXED, "var q = 0\nval v = F4.view_mut()\nfor x in F4 { v[3] = 50\n    q = q * 3 + x }",
        "q", 58),
    "fixed: view then for L": (FIXED, "GS.t = 1\nfor k in range(3011) { F4[3] = k % 9\n    FX.f[3] = k % 9\n    FH.f[3] = k % 9\n    var q = 0\n    val v = F4.view_mut()\n    for x in F4 { v[3] = 50\n        q = q * 3 + x }\n    GS.t = (GS.t * 5 + q) % 1009 }",
        "GS.t", 179),
    "enum: eq": (ENUMS, "var t = 0\nfor k in range(3011) { if col(k) == Col.Green { t += 1 } }",
        "t", 1004),
    "enum: ne": (ENUMS, "var t = 0\nfor k in range(3011) { if col(k) != Col.Green { t += 1 } }",
        "t", 2007),
    "enum: num": (ENUMS, "var t = 0\nfor k in range(3011) { t = (t * 3 + num(col(k))) % 1000 }",
        "t", 20),
    "enum: global": (ENUMS, "for k in range(3011) { if CV == Col.Red { CV = Col.Blue } else { CV = Col.Red } }",
        "num(CV)", 1),
    "enum: global after": (ENUMS, "for k in range(3011) { CV = col(k) }\nCV = CV",
        "num(CV)", 20),
    "enum: local": (ENUMS, "var c = Col.Red\nfor k in range(3011) { if c == Col.Red { c = col(k) } else { c = Col.Red } }",
        "num(c)", 20),
    "enum: obj": (ENUMS, "var t = 0\nfor k in range(3011) { var f = Cf(k)\n    f.step()\n    t = (t * 3 + f.num()) % 1000 }",
        "t", 790),
    "enum: obj field": (ENUMS, "for k in range(3011) { CF.step() }",
        "num(CF.c) * 10000 + CF.n", 3003014),
    "enum: obj handle": (ENUMS, "for k in range(3011) { CH.step() }",
        "CH.num()", 20),
    "enum: obj list": (ENUMS, "for k in range(3011) { CL[k % 3].step() }",
        "CL[0].num() * 1000000 + CL[1].num() * 1000 + CL[2].num()", 300020020),
    "enum: obj loop": (ENUMS, "var t = 0\nfor k in range(3011) { CL[k % 3].step()\n    for c in CL { t = (t * 3 + num(c.c)) % 1000 } }",
        "t", 61),
    "enum: lent var": (ENUMS, "for k in range(3011) { setc(CV, k) }",
        "num(CV)", 20),
    "enum: lent var field": (ENUMS, "for k in range(3011) { setc(CF.c, k) }",
        "num(CF.c)", 20),
    "enum: match int": (ENUMS, "var t = 0\nfor k in range(3011) { match k % 5 { \n        0 -> { t += 1 }\n        3 -> { t = t * 2 % 1000 }\n        else -> { t += 5 } } }",
        "t", 582),
    "enum: match int no else": (ENUMS, "var t = 0\nfor k in range(3011) { match k % 5 { \n        0 -> { t += 1 }\n        3 -> { t = t * 2 % 1000 }\n        else -> { } } }",
        "t", 7),
    "enum: match neg": (ENUMS, "var t = 0\nfor k in range(3011) { match k % 5 - 2 { \n        -1 -> { t += 1 }\n        1 -> { t = t * 2 % 1000 }\n        else -> { t += 5 } } }",
        "t", 586),
    "enum: match break": (ENUMS, "var t = 0\nfor k in range(3011) { match k { \n        2000 -> { break }\n        else -> { t += 5 } }\n    t += 1 }",
        "t", 12000),
    "enum: match cont": (ENUMS, "var t = 0\nfor k in range(3011) { match k % 3 { \n        2 -> { continue }\n        else -> { t += 5 } }\n    t += 1 }",
        "t", 12048),
    "enum: match calls": (ENUMS, "var t = 0\nfor k in range(3011) { match bump() % 3 { \n        0 -> { t += N }\n        1 -> { t = (t + bump()) % 997 }\n        else -> { t += 5 } } }",
        "t", 71),
    "enum: match nested": (ENUMS, "var t = 0\nfor k in range(3011) { match col(k) { \n        Col.Red -> { match k % 2 { \n                0 -> { t += 1 }\n                else -> { t += 2 } } }\n        Col.Green -> { t = t * 2 % 1000 }\n        Col.Blue -> { t += 5 } } }",
        "t", 110),
    "enum: explicit": (ENUMS, "var t = 0\nfor k in range(3011) { var c = Num.One\n    if k % 2 == 0 { c = Num.Ten }\n    if c == Num.Ten { t += 3 } }",
        "t", 4518),
    "enum: after enum write": (ENUMS, "for k in range(3011) { CV = col(k) }\nCV = Col.Red\nfor k in range(3) { CV = col(k + 1) }",
        "num(CV)", 1),
    "enum: copy obj": (ENUMS, "for k in range(3011) { CF = Cf(k) }",
        "num(CF.c) + CF.n", 3310),
    "enum: map obj": (ENUMS, "var mm: Map[Int, Cf] = Map()\nfor k in range(3011) { mm.put(k % 4, Cf(k)) }",
        "num(mm.get(1).c) + mm.get(2).n", 3011),
    "enum: interp": (ENUMS, "var t = 0\nfor k in range(3011) { val s = \"{num(col(k))}\"\n    t += 1 }",
        "t", 3011),
    "enum: in turn state": (ENUMS, "for k in range(3011) { CV = col(k)\n    CF.step() }",
        "num(CV) + num(CF.c)", 320),
    "enum: tuple": (ENUMS_1, "var t = 0\nfor k in range(3011) { val (c, n) = ct(k)\n    t = (t * 3 + num(c) + n) % 1000 }",
        "t", 801),
    "blocks: one": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: two": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    val e = D(k % 5)\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6300245),
    "blocks: named": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D.twice(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6630686),
    "blocks: changed": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = D(k % 7)\n    d.add(k)\n    d.n += 1\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5590102),
    "blocks: readonly": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + d.get2() + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6960103),
    "blocks: inner block": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    if k % 2 == 0 { val e = D(k % 5)\n        t += e.n }\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 8590584),
    "blocks: inner loop": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    for j in range(3) { val e = D(j)\n        t = (t + e.n * ENDS) % 1000 }\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3420152),
    "blocks: continue": (BLOCKS, "var t = 0\nfor k in range(3011) { if k % 5 == 0 { continue }\n    val d = D(k % 7)\n    if k % 3 == 0 { continue }\n    val e = D(1)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1020071),
    "blocks: break": (BLOCKS, "var t = 0\nfor k in range(3011) { for j in range(9) { val d = D(j)\n        if j == k % 7 { break }\n        val e = D(3)\n        t = (t + e.n * ENDS) % 1000 } }",
        "t * 10000 + ENDS + GS.t * 100000000", 7370406),
    "blocks: return": (BLOCKS, "var t = 0\nfor k in range(3011) { t = (t * 3 + use(k)) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6110893),
    "blocks: lent": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + sd(d, 1) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 8970103),
    "blocks: lent writes": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + sdw(d, 1) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2490895),
    "blocks: lent var": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = D(k % 7)\n    chd(d, k)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 330243),
    "blocks: nocopy": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = ND(k % 7)\n    d.add(3)\n    t = (t * 3 + snd(d, 1) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7430895),
    "blocks: handle in": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = HD(GS)\n    t = (t * 3 + GS.t) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 26405490001),
    "blocks: handle in two": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = HD(GS)\n    val e = HD(GA)\n    t = (t * 3 + GS.t + GA.t) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 26400980001),
    "blocks: list in": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = LD(k % 7)\n    t = (t * 3 + d.xs[0] + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2910686),
    "blocks: from fn": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = mkd(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: from fn2": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = mkd2(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1450367),
    "blocks: shared": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: copy of": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    val e = d\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5210394),
    "blocks: copy of changed": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    var e = d\n    e.add(3)\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2620406),
    "blocks: C copy": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = C(k % 7)\n    val e = d\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1360224),
    "blocks: C no copy": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = C(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9450001),
    "blocks: C var copy": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = C(k % 7)\n    var e = d\n    e.add(4)\n    d.add(2)\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5740224),
    "blocks: C copy unused": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = C(k % 7)\n    val e = d\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3920224),
    "blocks: C copy of copy": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = C(k % 7)\n    val e = d\n    val f = e\n    t = (t * 3 + f.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1790469),
    "blocks: C copy global": (BLOCKS, "var t = 0\nfor k in range(3011) { val e = CG\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 4970060),
    "blocks: C copy self": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = CC(k % 7)\n    val e = d\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 4360224),
    "blocks: D copy global": (BLOCKS, "var t = 0\nfor k in range(3011) { val e = DG\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9310840),
    "blocks: B copy": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = B(k % 7)\n    val e = d\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6920812),
    "blocks: B copy changed": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = B(k % 7)\n    var e = d\n    e.n = 4\n    d.n = 9\n    t = (t * 3 + d.n + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2580431),
    "blocks: B copy inner": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = B(k % 7)\n    for j in range(3) { val e = d\n        d.n += j\n        if e.n == 4 { break }\n        val f = e }\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6980496),
    "blocks: closure own": (BLOCKS, "var t = 0\nfor k in range(3011) { val f = func(x: Int) -> Int { val d = D(x)\n        return x + d.n + ENDS }\n    t = (t * 3 + f(2) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2970048),
    "blocks: stage own": (BLOCKS, "var t = 0\nfor k in range(3011) { t = (t * 3 + [1, k % 5].map(func(x: Int) -> Int { val d = D(x)\n        return x + d.n + ENDS }).sum() + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7580482),
    "blocks: match own": (BLOCKS, "var t = 0\nfor k in range(3011) { match k % 3 { \n        0 -> { val d = D(k % 7)\n            t += d.n }\n        else -> { val e = D(2)\n            t += e.n * ENDS } }\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3930584),
    "blocks: unused": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9520103),
    "blocks: while": (BLOCKS, "var t = 0\nfor k in range(3011) { var j = 0\n    while j < 3 { val d = D(j)\n        j += 1\n        t = (t * 3 + ENDS) % 1000 } }",
        "t * 10000 + ENDS + GS.t * 100000000", 9940968),
    "blocks: plain block": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    if true { val e = D(4) }\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1220880),
    "blocks: list in lent": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = LD(k % 7)\n    val f = func(x: Int) -> Int { return x + 1 }\n    t = (t * 3 + d.xs[1] + f(2) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 100686),
    "blocks: shared lent": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    d.add(2)\n    t = (t * 3 + shn(d) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1700895),
    "blocks: shared alias": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    val e = d\n    e.add(2)\n    t = (t * 3 + shn(d) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1700895),
    "blocks: shared inner alias": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    if k % 2 == 0 { val e = d\n        e.add(2) }\n    t = (t * 3 + shn(d) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7870259),
    "blocks: ret chain": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mk3(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1450367),
    "blocks: ret cond": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mk4(k)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2150742),
    "blocks: ret two": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mk5(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5930398),
    "blocks: ret copyb": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkb(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: ret nocopy": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkn2(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1450367),
    "blocks: rec": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkr(k % 4)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1260282),
    "blocks: arg order": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + sdw(d, ENDS) + d.n * ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2450895),
    "blocks: static": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D2.of(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1450367),
    "blocks: obj value lent list": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = LD(k % 7)\n    t = (t * 3 + lds(d) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 6630686),
    "blocks: drop in drop": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = DI(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1490394),
    "blocks: generic": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = GD[Int](k % 7)\n    t = (t * 3 + d.v + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2830793),
    "function: field": (FUNCS, "val d = Fn(dbl)\nvar t = 0\nfor k in range(3011) { t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: made": (FUNCS, "var t = 0\nfor k in range(3011) { val d = Fn(dbl)\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: made F3": (FUNCS, "var t = 0\nfor k in range(3011) { val d = F3()\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: global": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + GD.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 91600003),
    "function: handle": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + HS.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 91600003),
    "function: two": (FUNCS, "var t = 0\nfor k in range(3011) { var d = Fn(dbl)\n    if k % 2 == 0 { t = (t * 3 + GD.f(k)) % 1000 } else { t = (t * 5 + d.f(k)) % 1000 } }",
        "t * 100000 + W * 10 + G", 74000003),
    "function: param": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + app(dbl, k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: param2": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + app2(tri, k) + app(dbl, k)) % 1000 }",
        "t * 100000 + W * 10 + G", 77000003),
    "function: reads global": (FUNCS, "var t = 0\nfor k in range(3011) { G = (G * 3 + k) % 17\n    t = (t * 3 + app(rd, k)) % 1000 }",
        "t * 100000 + W * 10 + G", 59700010),
    "function: reads global f": (FUNCS, "var t = 0\nfor k in range(3011) { val d = Fn(rd)\n    G = (G * 3 + k) % 17\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 59700010),
    "function: method": (FUNCS, "var d = F2(addm, 1)\nfor k in range(3011) { d.go(k) }\nval t = d.n",
        "t * 100000 + W * 10 + G", 24100003),
    "function: direct": (FUNCS, "var t = 0\nfor k in range(3011) { val d = Tw(dbl, tri)\n    t = (t * 3 + d.f(k) - d.g(k)) % 1000 }",
        "t * 100000 + W * 10 + G", -35399997),
    "function: local val": (FUNCS, "var t = 0\nfor k in range(3011) { val g = dbl\n    t = (t * 3 + g(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: local val out": (FUNCS, "val g = dbl\nvar t = 0\nfor k in range(3011) { t = (t * 3 + g(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: top iface": (FUNCS, "val d = Sh(Sq(3))\nval t = d.s.area()",
        "t * 100000 + W * 10 + G", 900003),
    "late: readonly": (LATE, "var t = 0\nfor k in range(3011) { t = (t * 3 + OS[AT[0]].get(fl())) % 1000 }",
        "t", 363),
    "late: by value": (LATE, "var t = 0\nfor k in range(3011) { t = (t * 3 + bya(OS[AT[0]], fl())) % 1000 }",
        "t", 363),
    "late: handle": (LATE, "var t = 0\nfor k in range(3011) { t = (t * 3 + byh(HS[AT[0]], fl())) % 1000 }",
        "t", 363),
    "late: list": (LATE, "var t = 0\nfor k in range(3011) { t = (t * 3 + byl(RL[AT[0]], fl())) % 1000 }",
        "t", 363),
    "late: view": (LATE, "var t = 0\nfor k in range(3011) { t = (t * 3 + bw(RL[AT[0]], fl())) % 1000 }",
        "t", 363),
    "late: handle method": (LATE, "for k in range(3011) { HS[AT[0]].add(fl())\n    AT[0] = 0 }",
        "HS[0].n * 1000 + HS[1].n", 12020),
    "late: var, nothing written": (LATE, "for k in range(3011) { ch(OS[AT[1]].n, 1) }",
        "OS[0].n * 1000 + OS[1].n", 1031),
    "function: inside another": (NAMED, "var t = 0\nfor k in range(3011) { t = (t * 3 + inner(via, k)) % 1000\n    t = (t * 7 + inner(neg, k) + 100000) % 1000 }",
        "t", 90),
}

# Not told. What a loop over a map comes to by the order it goes in stays so: the
# language does not say the order.
NOT_TOLD = {
    "order: idx += f": (ORDER, "var xs = [0, 0, 0]\nfor k in range(3000) { xs[bump() % 3] += bump() % 5 }",
        "xs[0]*100000000+xs[1]*10000+xs[2]", 200020002000),
    "order: row push elem": (ORDER, "for k in range(3000) { YS[0] = 0\n    XX[YS[0]].push(by()) }",
        "XX[0].len()+XX[1].len()*10000", 30010001),
    "order: row push var": (ORDER, "for k in range(3000) { var q = 0\n    XX[q].push(bv(q)) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: row push var2": (ORDER, "for k in range(3000) { var q = 0\n    XX[bv(q)].push(q) }",
        "XX[0].len()+XX[1].len()*10000+XX[1][5]", 30010002),
    "order: stage reduce": (ORDER, "var c = 0\nfor k in range(3000) { N = 0\n    c += XX[N].reduce(bump(), func(a: Int, x: Int) -> Int { return a + x + N }) % 100 }",
        "c", 6000),
    "order: AL.t push": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[AL[0].t].push(wal()) }",
        "XX[0].len()+XX[1].len()*10000", 30010001),
    "order: FF push": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    XX[FF[0]].push(fy()) }",
        "XX[0].len()+XX[1].len()*10000", 13001),
    "order: RR push at": (ORDER2, "for k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    RR.rows[RR.at[0]].push(RR.nx()) }",
        "RR.rows[0].len()+RR.rows[1].len()*10000", 30010001),
    "order: MS val2": (ORDER2, "var c = 0\nfor k in range(3000) { YS[0] = 0\n    N = 0\n    AL[0].t = 0\n    FF[0] = 0\n    RR.n = 0\n    RR.at[0] = 0\n    MS[YS[0]].put(YS[0], by())\n    c += MS[0].len() }",
        "c", 0),
    "map: mod neg": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t + a - b) % 1000 } }",
        "t", -75),
    "map: mod start neg": (MAPS, "var t = -5\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t + b) % 1000 } }",
        "t", 150),
    "map: mod two": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t + b) % 1000\n        t = (t + b) % 7 } }",
        "t", 6),
    "map: mod and plus": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t + b) % 1000\n        t += b } }",
        "t", 310),
    "map: mod mult": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t = (t * 3 + b) % 1000 } }",
        "t", 721),
    "map: max and min": (MAPS, "var m = 0\nGM.put(3 % 5, 3 % 11)\n    GM.put(1, 5)\nfor b in GM.values() { m = max(m, b)\n    m = min(m, 4) }",
        "m", 4),
    "map: arg max": (MAPS, "var m = 0\nvar q = 0\nGM.put(3 % 5, 3 % 11)\n    GM.put(1, 3)\nfor (a, b) in GM { if b > m { m = b\n        q = a } }",
        "q", 1),
    "map: last": (MAPS, "var m = 0\nGM.put(2, 7)\nGM.put(1, 3)\nfor (a, b) in GM { m = b }",
        "m", 7),
    "map: last if": (MAPS, "var m = 0\nGM.put(2, 7)\nGM.put(1, 3)\nfor (a, b) in GM { if b > 1 { m = b } }",
        "m", 7),
    "map: xor plus": (MAPS, "var t = 0\nfor k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { t ^= b * 3\n        t += 1 } }",
        "t", 14546),
    "map: self field, own": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    TT.alls(GM) }",
        "TT.n", 113243645),
    "map: two hidden, two ways": (MAPS, "N = 1\nGM.put(1, 2)\nGM.put(2, 5)\nTT.twox(GM, N)",
        "N", 4),
    "map: two hidden, two ways one": (MAPS, "TT.n = 1\nGM.put(1, 2)\nGM.put(2, 5)\nTT.twox(GM, TT.n)",
        "TT.n", 22),
    "map: lent is global": (MAPS, "N = 1\nGM.put(1, 2)\nGM.put(2, 5)\nvar t = 0\naddg(N, GM)",
        "N", 42),
    "map: field mod": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 11)\n    for (a, b) in GM { TT.a.t = (TT.a.t + b) % 1000 } }",
        "TT.a.t", 155),
    "map: values handles alias": (MAPS, "MH.put(1, GS)\nMH.put(2, GSH)\nGSH.t = 5\nGS.t = 3\nfor a in MH.values() { GSH.t += a.t }",
        "GSH.t", 16),
    "map: sum alias": (MAPS, "for k in range(3011) { GM.put(k % 5, k % 9)\n    addto(G.t, GM)\n    G.t = G.t % 1000 }",
        "G.t", 470),
    "map: int8 mod": (MAPS, "var t: Int8 = 0\nvar m8: Map[Int, Int8] = Map()\nfor k in range(3011) { m8.put(k % 5, Int8(k % 90))\n    for (a, b) in m8 { t = (t + b) % 100 } }",
        "t", 63),
    "calls: hrx": (CALLS, "var t = 0\nfor k in range(3011) { hrx(k % 4).add(1) }",
        "GS.t", 506),
    "calls: push global list": (CALLS, "var t = 0\nfor k in range(3011) { AL.push(mk(k)) }",
        "AL[7].t", 4),
    "fixed: nested for": (FIXED, "var q = 0\nfor x in F4 { for y in F4 { F4[3] = F4[3] + 1\n        q = (q * 3 + x + y) % 10007 } }",
        "q", 1083),
    "fixed: nested for2": (FIXED, "var q = 0\nfor x in F4 { F4[3] = F4[3] + 1\n    for y in F4 { q = (q * 3 + x + y) % 10007 } }",
        "q", 8632),
    "enum: list lit": (ENUMS, "var t = 0\nfor k in range(3011) { val cs = [Col.Red, Col.Blue]\n    if cs[k % 2] == Col.Red { t += 1 } }",
        "t", 1506),
    "enum: map": (ENUMS, "var mm: Map[Int, Col] = Map()\nfor k in range(3011) { mm.put(k % 4, col(k)) }",
        "num(mm.get(1))", 1),
    "enum: payload": (ENUMS, "var t = 0\nfor k in range(3011) { val o = Opt.Som(k)\n    match o { \n        Opt.Som(v) -> { t = (t + v) % 1000 }\n        Opt.Non -> { t += 1 } } }",
        "t", 555),
    "blocks: nested": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = DD(k % 7)\n    t = (t * 3 + d.d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1490394),
    "blocks: nested no own": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = NB(k % 7)\n    t = (t * 3 + d.d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: temp": (BLOCKS, "var t = 0\nfor k in range(3011) { t = (t * 3 + D(k % 7).n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1840103),
    "blocks: temp arg": (BLOCKS, "var t = 0\nfor k in range(3011) { t = (t * 3 + sd(D(k % 7), 1) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7570103),
    "blocks: replaced": (BLOCKS, "var t = 0\nfor k in range(3011) { var d = D(k % 7)\n    d = D(2)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3920217),
    "blocks: closure": (BLOCKS, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    val f = func(x: Int) -> Int { return x + d.n }\n    t = (t * 3 + f(2) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 2950394),
    "blocks: closure unused": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    val f = func(x: Int) -> Int { return x + d.n }\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7770394),
    "blocks: stage captures": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    t = (t * 3 + [1, 2].map(func(x: Int) -> Int { return x + d.n }).sum() + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5500394),
    "blocks: map shared drop": (BLOCKS2, "var t = 0\nfor k in range(3011) { MSD.put(k % 3, shared D(k % 7))\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3470861),
    "blocks: map shared drop2": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    MSD.put(k % 3, d)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3470861),
    "blocks: map drop": (BLOCKS2, "var t = 0\nfor k in range(3011) { MVD.put(k % 3, D(k % 7))\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3470861),
    "blocks: map drop remove": (BLOCKS2, "var t = 0\nfor k in range(3011) { if k % 50 == 0 { MVD.put(k % 3, D(k % 7)) }\n    val z = MVD.remove(k % 3)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9940498),
    "blocks: map get": (BLOCKS2, "var t = 0\nfor k in range(3011) { MVD.put(1, D(3))\n    t = (t * 3 + MVD.get(1).n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 5820793),
    "blocks: shared kept": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    val hs = [d]\n    t = (t * 3 + hs[0].n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: shared in callee": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = shared D(k % 7)\n    keepit(d)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9520707),
    "blocks: shared ret": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mksd(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: shared ret2": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mksd2(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1450367),
    "blocks: shared ret unused": (BLOCKS2, "var t = 0\nfor k in range(3011) { mksd(k % 7)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 8120103),
    "blocks: ret temp": (BLOCKS2, "var t = 0\nfor k in range(3011) { t = (t * 3 + mkd(k % 7).n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1840103),
    "blocks: ret arg": (BLOCKS2, "var t = 0\nfor k in range(3011) { t = (t * 3 + sd(mkd(k % 7), 1) + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7570103),
    "blocks: ret unused": (BLOCKS2, "var t = 0\nfor k in range(3011) { mkd(k % 7)\n    t = (t * 3 + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 8120103),
    "blocks: ret copyb2": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkb2(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "blocks: ret copyb3": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkb3(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9450001),
    "blocks: ret global": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = mkg()\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9310840),
    "blocks: ret param": (BLOCKS2, "var t = 0\nfor k in range(3011) { val a = D(k % 7)\n    val d = mkp(a)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1490394),
    "blocks: dotcopy": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    val e = d.copy()\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 1490394),
    "blocks: dotcopy b": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = B(k % 7)\n    val e = d.copy()\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3200812),
    "blocks: field copy": (BLOCKS2, "var t = 0\nfor k in range(3011) { val e = NBG.d\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7700576),
    "blocks: elem copy": (BLOCKS2, "var t = 0\nfor k in range(3011) { val e = LDG[k % 2]\n    t = (t * 3 + e.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 7150630),
    "blocks: for over": (BLOCKS2, "var t = 0\nfor k in range(3011) { for e in LDG { t = (t * 3 + e.n + ENDS) % 1000 } }",
        "t * 10000 + ENDS + GS.t * 100000000", 6670001),
    "blocks: for over w": (BLOCKS2, "var t = 0\nfor k in range(3011) { for e in LDG { ENDS = (ENDS + 1) % 1009\n        t = (t * 3 + e.n + ENDS) % 1000 } }",
        "t * 10000 + ENDS + GS.t * 100000000", 5630978),
    "blocks: tuple": (BLOCKS2, "var t = 0\nfor k in range(3011) { val (a, b) = (D(1), k)\n    t = (t * 3 + a.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 4840793),
    "blocks: heap": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = heap D(k % 7)\n    t = (t * 3 + d.n + ENDS) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 9450001),
    "blocks: defer": (BLOCKS2, "var t = 0\nfor k in range(3011) { val d = D(k % 7)\n    defer t = (t + ENDS) % 1000\n    t = (t * 3 + d.n) % 1000 }",
        "t * 10000 + ENDS + GS.t * 100000000", 3240103),
    "function: writes": (FUNCS, "var t = 0\nfor k in range(3011) { val d = Fn(wr)\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 134715553),
    "function: writes param": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + app(wr, k)) % 1000 }",
        "t * 100000 + W * 10 + G", 134715553),
    "function: recursive": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + app(recu, k % 5)) % 1000 }",
        "t * 100000 + W * 10 + G", 91200003),
    "function: changed": (FUNCS, "var d = Fn(dbl)\nvar t = 0\nfor k in range(3011) { if k == 1000 { d.f = tri }\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 41600003),
    "function: changed before": (FUNCS, "GV.f = dbl\nvar t = 0\nfor k in range(3011) { t = (t * 3 + GV.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 56200003),
    "function: lambda": (FUNCS, "var t = 0\nfor k in range(3011) { val d = Fn(func(x: Int) -> Int { return x + 3 })\n    t = (t * 3 + d.f(k)) % 1000 }",
        "t * 100000 + W * 10 + G", 50000003),
    "function: lambda param": (FUNCS, "var t = 0\nfor k in range(3011) { t = (t * 3 + app(func(x: Int) -> Int { return x + k }, 2)) % 1000 }",
        "t * 100000 + W * 10 + G", 92700003),
    "function: map": (FUNCS, "for k in range(3011) { MF.put(k % 3, F2(addm, k)) }\nval t = MF.get(1).f(2, 3) + MF.get(1).n",
        "t * 100000 + W * 10 + G", 301900003),
    "function: in turn": (FUNCS, "GV.f = dbl\nval t = GV.f(3)",
        "t * 100000 + W * 10 + G", 600003),
    "late: method": (LATE, "for k in range(3011) { OS[AT[0]].add(fl())\n    AT[0] = 0 }",
        "OS[0].n * 1000 + OS[1].n", 1031),
    "late: method of a field": (LATE, "for k in range(3011) { WS[AT[0]].a.add(fl())\n    AT[0] = 0 }",
        "WS[0].a.n * 1000 + WS[1].a.n", 1031),
    "late: var number": (LATE, "for k in range(3011) { ch(OS[AT[0]].n, fl())\n    AT[0] = 0 }",
        "OS[0].n * 1000 + OS[1].n", 1031),
    "late: var list": (LATE, "for k in range(3011) { chl(RL[AT[0]], fl())\n    AT[0] = 0 }",
        "RL[0][0] * 1000 + RL[1][0]", 1031),
    "function: replaced by an argument": (NAMED, "val t = F(change(0))",
        "t", 1),
}


if __name__ == "__main__":
    long_loop_matrix.SHAPES, long_loop_matrix.GAPS = SHAPES, NOT_TOLD
    long_loop_matrix.UNTOLD, long_loop_matrix.IN_TURN = {}, {}
    sys.exit(long_loop_matrix.main())
