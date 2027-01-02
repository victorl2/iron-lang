#!/usr/bin/env python3
"""When does a value with a `drop` block end? (#3879)

A build without the checker follows the turns of a parallel `for` with the
values they have, and a `drop` block that runs at another moment than the pass
thinks gives another number. Here the program says when: each shape writes what
happens, in order, into one number (`Log.n`), and a build of all shapes prints
the numbers. Then the numbers are written into two programs:

  own    each turn writes an element of its own when the number is that one,
         and else both write one: refused only when the pass has another number.
  race   the other way round: refused when the pass has the number.

A shape in LEFT is not followed to its end, and its race is accepted.

turn_end_shapes.py has more of them, for which other declarations are needed.

Usage: turn_end_matrix.py IRONC WORKDIR [-jN]
"""
import concurrent.futures
import os
import re
import subprocess
import sys

from turn_end_shapes import GROUPS as MORE

HEAD = '''object Log { var n: Int
    init() { self.n = 1 }
    func add(k: Int) { self.n = (self.n * 31 + k) % 1000003 } }
object Page { var n: Int
    init() { self.n = 0 } }
object D { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    func n() -> Int { self.c.add(self.k + 100)
        return self.k }
    readonly func me() -> D { return D(self.c, self.k + 10) }
    drop { self.c.add(self.k + 200) } }
nocopy object U { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    func n() -> Int { self.c.add(self.k + 100)
        return self.k }
    drop { self.c.add(self.k + 200) } }
object H { val d: D
    val e: D }
object Q { var n: Int
    var o: D?
    init() { self.n = 0
        self.o = null } }
enum En { No, Has(D), Two(D, D) }
object W { val h: shared D }
interface Sh { readonly func id() -> Int }
object S1 impl Sh { val c: shared Log
    val k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    readonly func id() -> Int { return self.k }
    drop { self.c.add(self.k + 200) } }
nocopy object NN { val u: U
    val k: Int }
object K { val d: D
    init(d: D) { self.d = d } }
object C1 { val k: Int
    init(k: Int) { self.k = k }
    readonly func plus(a: Int) -> Int { return self.k + a } }
object C2 { val k: Int }
object C3 { val h: H
    val z: Int }
object XD { val d: D
    val xs: [D]
    val ks: [Int]
    init(c: shared Log, k: Int) { self.d = D(c, k)
        self.xs = [D(c, k + 1), D(c, k + 2)]
        self.ks = [k] } }
enum E2 { A(Int), B }
func see(d: D) -> Int { d.c.add(d.k + 300)
    return d.k }
func seeu(d: U) -> Int { d.c.add(d.k + 300)
    return d.k }
func seesh(d: shared D) -> Int { d.c.add(d.k + 300)
    return d.k }
func shu(d: shared U) -> Int { return d.k }
func seei(s: Sh) -> Int { return s.id() }
func num(c: shared Log, k: Int) -> Int { c.add(k + 400)
    return k }
func two(c: shared Log, a: Int, b: Int) -> Int { c.add(500)
    return a + b }
func dd(a: D, b: D) -> Int { a.c.add(501)
    return a.k + b.k }
func mk(c: shared Log, k: Int) -> D { return D(c, k) }
func mkp(c: shared Log, k: Int) -> D { return D(c, k + 5) }
func adder(d: D) -> func() -> Int { val e = d
    return func() -> Int { return e.k } }
func pass(d: D) -> D { return d }
func mksh(c: shared Log, k: Int) -> shared D { return shared D(c, k) }
func swapd(c: shared Log, var d: D) { d = D(c, 9)
    c.add(502) }
func opt(c: shared Log, k: Int) -> D? { return D(c, k) }
func mkl(c: shared Log, k: Int) -> [D] { return [D(c, k), D(c, k + 1)] }
func idn(k: Int) -> Int { return k }
func g2(d: D, k: Int) -> Int { d.c.add(503)
    return k }
func rk(c: shared Log, k: Int) -> Int { return idn(D(c, k).k) + num(c, 3) }
func rd(c: shared Log, k: Int) -> D { return D(c, idn(D(c, k).k) + 1) }
func mm(c: shared Log) -> Map[Int, D] { var m: Map[Int, D] = Map()
    m.put(1, D(c, 1))
    return m }
val M1 = Mutex(1)
func if_(o: D?) -> Int { if o == null { return 0 }
    return o.k }
func hit(p: shared Page) { p.n += 1 }
'''

# One shape in a line; `|` ends a line of the program.
SHAPES = r'''
val n = two(c, D(c, 1).k + 0, num(c, 3))|c.add(n)
val n = two(c, idn(D(c, 1).k), num(c, 3))|c.add(n)
val n = two(c, idn(D(c, 1).k + 0), num(c, 3))|c.add(n)
val n = two(c, num(c, 3), D(c, 1).k + num(c, 4))|c.add(n)
val n = idn(D(c, 1).k) + num(c, 3)|c.add(n)
val n = idn(D(c, 1).k * 2) + num(c, 3)|c.add(n)
val n = two(c, two(c, D(c, 1).k, 0), num(c, 3)) + num(c, 4)|c.add(n)
val n = seesh(shared D(c, 1)) + num(c, 3)|c.add(n)
val n = seesh(mksh(c, 1)) + num(c, 3)|c.add(n)
val n = mksh(c, 1).k + num(c, 3)|c.add(n)
val n = mksh(c, 1).n() + num(c, 3)|c.add(n)
val n = two(c, mksh(c, 1).k, num(c, 3))|c.add(n)
val n = two(c, seesh(shared D(c, 1)), num(c, 3))|c.add(n)
val n = seei(S1(c, 1)) + num(c, 3)|c.add(n)
val n = seei(S1(c, 1)) + seei(S1(c, 2)) + num(c, 3)|c.add(n)
val n = two(c, seei(S1(c, 1)), num(c, 3)) + num(c, 4)|c.add(n)
val n = [D(c, 1).k, num(c, 3)][0] + num(c, 4)|c.add(n)
val n = [D(c, 1), D(c, 2)][1].k + num(c, 3)|c.add(n)
val n = [D(c, 1), D(c, 2)].len() + num(c, 3)|c.add(n)
val n = mkl(c, 1)[1].k + num(c, 3)|c.add(n)
val n = mkl(c, 1).len() + num(c, 3)|c.add(n)
val n = two(c, mkl(c, 1)[1].k, num(c, 3))|c.add(n)
val n = see(mkl(c, 1)[1]) + num(c, 3)|c.add(n)
val n = mkl(c, 1)[1].n() + num(c, 3)|c.add(n)
val n = H(D(c, 1), D(c, 2)).e.n() + num(c, 3)|c.add(n)
val n = see(H(D(c, 1), D(c, 2)).e) + num(c, 3)|c.add(n)
val n = K(D(c, 1)).d.k + num(c, 3)|c.add(n)
val n = [4, 5, 6][D(c, 1).k] + num(c, 3)|c.add(n)
val n = [4, 5, 6][see(D(c, 1))] + num(c, 3)|c.add(n)
val n = -D(c, 1).k + num(c, 3)|c.add(n)
val n = -see(D(c, 1)) + num(c, 3)|c.add(n)
val n = Q().n + see(D(c, 1)) * D(c, 2).k + num(c, 3)|c.add(n)
val n = U(c, 1).k + num(c, 3)|c.add(n)
val n = two(c, U(c, 1).k, num(c, 3)) + num(c, 4)|c.add(n)
val n = seeu(U(c, 1)) * two(c, U(c, 2).k, num(c, 3)) + num(c, 4)|c.add(n)
val n = NN(U(c, 1), 2).k + num(c, 3)|c.add(n)
val n = NN(U(c, 1), 2).u.k + num(c, 3)|c.add(n)
val n = seeu(NN(U(c, 1), 2).u) + num(c, 3)|c.add(n)
val n = dd(D(c, 1), D(c, D(c, 2).k + 5)) + num(c, 3)|c.add(n)
val n = dd(D(c, 1), mk(c, D(c, 2).k)) + num(c, 3)|c.add(n)
val n = D(c, D(c, 1).k + 1).k + num(c, 3)|c.add(n)
val n = D(c, see(D(c, 1)) + 1).k + num(c, 3)|c.add(n)
val n = see(D(c, 1).me()) + num(c, 3)|c.add(n)
val n = D(c, 1).me().me().k + num(c, 3)|c.add(n)
val n = D(c, 1).me().n() + num(c, 3)|c.add(n)
val n = two(c, D(c, 1).me().k, num(c, 3)) + num(c, 4)|c.add(n)
val n = min(D(c, 1).k, num(c, 3)) + num(c, 4)|c.add(n)
val n = min(see(D(c, 1)), num(c, 3)) + num(c, 4)|c.add(n)
val n = D(c, 1).k.to_string().len() + num(c, 3)|c.add(n)
val n = see(D(c, 1)).to_string().len() + num(c, 3)|c.add(n)
val n = "{D(c, 1).k}{num(c, 3)}".len() + num(c, 4)|c.add(n)
val n = "{two(c, D(c, 1).k, 3)}{num(c, 3)}".len() + num(c, 4)|c.add(n)
val n = W(shared D(c, 1)).h.k + num(c, 3)|c.add(n)
val n = Int(D(c, 1).k) + num(c, 3)|c.add(n)
val n = (func(d: D) -> Int { return d.k })(D(c, 1)) + num(c, 3)|c.add(n)
val n = D(c, num(c, 1)).k + D(c, num(c, 2)).k + num(c, 3)|c.add(n)
val n = dd(D(c, num(c, 1)), D(c, num(c, 2))) + num(c, 3)|c.add(n)
val n = D(c, 1).n() * D(c, 2).k - dd(D(c, 3), D(c, 4)) + num(c, 3)|c.add(n)
var q = Q()|q.n = D(c, 1).k|c.add(715)
var q = Q()|q.n = see(D(c, 1))|c.add(715)
var q = Q()|q.n += D(c, 1).k + num(c, 3)|c.add(715)
var q = Q()|q.o = D(c, 1)|c.add(715)|q.o = D(c, 2)|c.add(716)|q.o = null|c.add(717)
var xs = [0]|xs.push(D(c, 1).k)|c.add(715)
var xs = [0]|xs.push(see(D(c, 1)))|c.add(715)
var xs = [0, 0]|xs[D(c, 1).k] = D(c, 2).k + num(c, 3)|c.add(715)
var ds = [D(c, 1)]|val x = ds.get(0)|c.add(715)
var ds = [D(c, 1)]|val x = ds[0]|c.add(715)
var ds = [D(c, 1)]|val n = ds[0].k + num(c, 3)|c.add(715)
var ds = [D(c, 1)]|val n = see(ds[0]) + num(c, 3)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val d = ds.remove(0)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.remove(0)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.insert(0, D(c, 3))|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.insert(1, D(c, 3))|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.reverse()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val es = ds.take()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val es = ds.copy()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val es = ds[0..1]|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.pop()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|for d in ds { c.add(714 + d.k) }|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val n = ds.pop().k + num(c, 3)|c.add(715)
var ds: [D] = []|val e = D(c, 1)|ds.push(e)|c.add(715)
var ds: [D] = []|ds.push(mk(c, 1))|c.add(715)
var ds = [D(c, 1)]|ds = [D(c, 2)]|c.add(715)
var ds = [D(c, 1)]|ds.set(0, D(c, 2))|c.add(715)
val ds = mkl(c, 1)|c.add(715)
val f = [D(c, 1), D(c, 2)]|val g: [D; 2] = [D(c, 3), D(c, 4)]|c.add(715)
val g: [D; 2] = [D(c, 3), D(c, 4)]|val h = g|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = m.get(1)|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = m.get(1).k + num(c, 3)|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val x = m.remove(1)|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.clear()|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|for v in m.values() { c.add(714 + v.k) }|c.add(715)
var m: Map[Int, shared D] = Map()|m.put(1, shared D(c, 1))|m.put(1, shared D(c, 2))|c.add(715)
val e = En.Has(D(c, 1))|c.add(715)
val e = En.Two(D(c, 1), D(c, 2))|c.add(715)
val e = En.Has(D(c, 1))|match e {| En.Has(d) -> { c.add(709 + d.k) }| else -> {}|}|c.add(715)
match En.Has(D(c, 1)) {| En.Has(d) -> { c.add(709 + d.k) }| else -> {}|}|c.add(715)
match D(c, 1).k {| 1 -> { c.add(709) }| else -> {}|}|c.add(715)
match see(D(c, 1)) {| 1 -> { c.add(709) }| else -> {}|}|c.add(715)
var e = En.Has(D(c, 1))|e = En.No|c.add(715)
val o: D? = D(c, 1)|c.add(715)
var o: D? = D(c, 1)|o = null|c.add(715)
val o = opt(c, 1)|if o != null { c.add(707 + o.k) }|c.add(715)
if opt(c, 1) != null { c.add(707) }|c.add(715)
var a = D(c, 1)|a = D(c, 2)|c.add(715)
var a = D(c, 1)|val c2 = D(c, 3)|a = c2|c.add(715)
var a = D(c, 1)|swapd(c, a)|c.add(715)
var a = shared D(c, 1)|a = shared D(c, 2)|c.add(715)
var a = shared D(c, 1)|val c2 = a|a = shared D(c, 2)|c.add(715)
var a = shared D(c, 1)|val c2 = [a, a]|c.add(715)
val c2 = [shared D(c, 1), shared D(c, 2)]|c.add(715)
val a = shared D(c, 1)|val w = W(a)|c.add(715)
val w = W(shared D(c, 1))|c.add(715)
val a = shared D(c, 1)|var hs: [shared D] = []|hs.push(a)|c.add(715)|hs.clear()|c.add(716)
var hs = [shared D(c, 1)]|val a = hs[0]|hs.clear()|c.add(716)
var hs = [shared D(c, 1)]|if true {| val a = hs[0]| hs.clear()| c.add(716)|}|c.add(715)
var hs = [shared D(c, 1)]|val a = hs.pop()|c.add(716)
val a = shared D(c, 1)|val w = a.weak()|c.add(715)
val t = (shared D(c, 1), 2)|c.add(715)
val t = (D(c, 1), shared D(c, 2), D(c, 3))|val (x, y, z) = t|c.add(715)
val (x, y) = (shared D(c, 1), 2)|c.add(715)
val f = func() -> D { return D(c, 1) }|val n = f().k + num(c, 3)|c.add(715)
val d = D(c, 1)|val f = func() -> Int { return d.k }|c.add(715 + f())
val d = shared D(c, 1)|val f = func() -> Int { return d.k }|c.add(715 + f())
val h = spawn("t") { return D(c, 1) }|val d = await h|c.add(716)
val h = spawn("t") { return shared D(c, 1) }|val d = await h|c.add(716)
val h = spawn("t") { return [D(c, 1), D(c, 2)] }|val d = await h|c.add(716)
val h = spawn("t") { return D(c, 1) }|val n = see(await h) + num(c, 3)|c.add(716)
val h = spawn("t") { return (D(c, 1), 2) }|val (d, n) = await h|c.add(716)
val d = D(c, 1)|val h = spawn("t") { return d.k }|val n = await h|c.add(716)
val m = Mutex(D(c, 1))|c.add(715)
val m = Mutex(D(c, 1))|m.lock().set(D(c, 2))|c.add(715)
val i: Sh = S1(c, 1)|c.add(715)
val u = U(c, 1)|c.add(715)
var us: [U] = []|us.push(U(c, 1))|us.push(U(c, 2))|c.add(715)
val n = seeu(U(c, 1))|c.add(715)
seeu(U(c, 1))|c.add(715)
if seeu(U(c, 1)) > 0 { c.add(700) }|c.add(715)
if U(c, 1).k > 0 { c.add(700) }|c.add(715)
if see(D(c, 1)) > 0 and see(D(c, 2)) > 0 and num(c, 3) > 0 { c.add(700) }|c.add(715)
if seeu(U(c, 1)) > 0 and seeu(U(c, 2)) > 0 { c.add(700) }|c.add(715)
for r in range(see(D(c, 2))) { c.add(714) }|c.add(715)
for r in range(D(c, 2).k) { c.add(714) }|c.add(715)
for d in mkl(c, 1) { c.add(714 + d.k) }|c.add(715)
for d in [D(c, 1), D(c, 2)] { c.add(714 + d.k) }|c.add(715)
var n = 0|while see(D(c, n)) < 2 { n += 1|c.add(700) }|c.add(715)
val x = K(D(c, 1))|c.add(715)
val x = K(mk(c, 1))|c.add(715)
val x = H(mk(c, 1), D(c, 2)).d|c.add(715)
val x = mkl(c, 1)[0]|c.add(715)
val x = shared H(D(c, 1), D(c, 2))|c.add(715)
D(c, 1)|c.add(715)
mk(c, 1)|c.add(715)
mkl(c, 1)|c.add(715)
shared D(c, 1)|c.add(715)
val x = D(c, 1)|if true { val y = x|c.add(700) }|c.add(715)
defer c.add(701)|val d = D(c, 1)|c.add(715)
val n = C1(D(c, 1).k).k + num(c, 3)|c.add(n)
val n = C2(D(c, 1).k).k + num(c, 3)|c.add(n)
val n = C1(4).plus(D(c, 1).k) + num(c, 3)|c.add(n)
val n = C1(D(c, 1).k).plus(num(c, 3)) + num(c, 4)|c.add(n)
val n = (func(k: Int) -> Int { return k })(D(c, 1).k) + num(c, 3)|c.add(n)
val n = [D(c, 1).k, 2].len() + num(c, 3)|c.add(n)
val n = two(c, H(D(c, 1), D(c, 2)).e.k, num(c, 3)) + num(c, 4)|c.add(n)
val n = H(D(c, 1), D(c, 2)).e.k + num(c, 3)|c.add(n)
val n = C3(H(D(c, 1), D(c, 2)), 3).h.e.k + num(c, 3)|c.add(n)
val n = two(c, C3(H(D(c, 1), D(c, 2)), 3).h.e.k, num(c, 3)) + num(c, 4)|c.add(n)
val n = two(c, C3(H(D(c, 1), D(c, 2)), 3).z, num(c, 3)) + num(c, 4)|c.add(n)
val n = g2(D(c, 1), D(c, 2).k) + num(c, 3)|c.add(n)
val n = g2(D(c, 1), num(c, 5)) + num(c, 3)|c.add(n)
val n = g2(D(c, 1), see(D(c, 2))) + num(c, 3)|c.add(n)
val n = g2(D(c, 1), U(c, 2).k) + num(c, 3)|c.add(n)
val n = two(c, two(c, D(c, 1).k, D(c, 2).k), D(c, 3).k) + num(c, 4)|c.add(n)
val n = two(c, K(D(c, 1)).d.k, num(c, 3)) + num(c, 4)|c.add(n)
val n = two(c, W(shared D(c, 1)).h.k, num(c, 3)) + num(c, 4)|c.add(n)
val n = C1(4).plus(see(D(c, 1))) + num(c, 3)|c.add(n)
val n = [1, 2, 3].get_unchecked(D(c, 1).k) + num(c, 3)|c.add(n)
val n = D(c, 1).me().n() * D(c, 2).me().n() + num(c, 3)|c.add(n)
val n = K(D(c, 1)).d.n() + num(c, 3)|c.add(n)
val n = H(mk(c, 1), D(c, 2)).d.me().k + num(c, 3)|c.add(n)
val n = max(1, D(c, 1).k) + num(c, 3)|c.add(n)
val n = (D(c, 1).k) + num(c, 3)|c.add(n)
val n = two(c, (D(c, 1).k), num(c, 3)) + num(c, 4)|c.add(n)
val n = two(c, -D(c, 1).k, num(c, 3)) + num(c, 4)|c.add(n)
val n = two(c, D(c, 1).k * D(c, 2).k, num(c, 3)) + num(c, 4)|c.add(n)
val n = idn(idn(D(c, 1).k)) + num(c, 3)|c.add(n)
val n = idn(see(D(c, 1))) + num(c, 3)|c.add(n)
val n = D(c, 1).k + D(c, 2).k + num(c, 3)|c.add(n)
val n = D(c, 1).k + idn(D(c, 2).k) + U(c, 5).k + idn(D(c, 6).k) + num(c, 3)|c.add(n)
val h = shared D(c, 1)|val n = two(c, h.k, num(c, 3))|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = two(c, m.get(1).k, num(c, 3)) + num(c, 4)|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = see(m.get(1)) + num(c, 3)|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|val n = m.get(1).n() + num(c, 3)|c.add(715)
var ds = [D(c, 1)]|val n = two(c, ds[0].k, num(c, 3)) + num(c, 4)|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val n = two(c, ds.pop().k, num(c, 3)) + num(c, 4)|c.add(715)
var ds = [D(c, 1)]|val o = ds.get(0)|if o != null { c.add(705) }|c.add(715)
var ds = [D(c, 1)]|if ds.get(0) != null { c.add(705) }|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.forEach(func(d: D) { c.add(702 + d.k) })|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val ks = ds.map(func(d: D) -> Int { return d.k })|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val fs = ds.filter(func(d: D) -> Bool { return d.k > 1 })|c.add(715)
var ds = [D(c, 1), D(c, 2)]|val fs = [1, 2].map(func(k: Int) -> D { return D(c, k + 5) })|c.add(715)
val hs = [shared D(c, 1), shared D(c, 2)]|for h in hs { c.add(714 + h.k) }|c.add(715)
val hs = [shared D(c, 1), shared D(c, 2)]|val fs = hs.filter(func(d: shared D) -> Bool { return d.k > 1 })|c.add(715)
val hs = [shared D(c, 1), shared D(c, 2)]|val es = hs[1..2]|c.add(715)
var h = H(D(c, 1), D(c, 2))|c.add(715)|h = H(D(c, 3), D(c, 4))|c.add(716)
val x = K(D(c, 1))|val y = x.d|c.add(715)
var fs: [func() -> Int] = []|val d = D(c, 1)|fs.push(func() -> Int { return d.k })|c.add(715)
var m: Map[Int, func() -> Int] = Map()|val d = D(c, 1)|m.put(1, func() -> Int { return d.k })|c.add(715)|m.clear()|c.add(716)
for k in range(2) { val d = D(c, k)|c.add(714) }|c.add(715)
for k in range(2) { if k == 1 { break }|val d = D(c, k)|c.add(714) }|c.add(715)
val (a, n) = (D(c, 1), see(D(c, 2)))|c.add(715)
val t = (D(c, 1), 2)|val (a, n) = t|c.add(715)
val x = (D(c, 1).k, 2)|c.add(715)
val e = E2.A(D(c, 1).k)|c.add(715)
println("{D(c, 1).k} {num(c, 3)}")
println("{idn(D(c, 1).k)}")|c.add(715)
val x = idn(D(c, 1).k)|c.add(715)
idn(D(c, 1).k)|c.add(715)
val d = shared D(c, 1)|val h = spawn("t") { c.add(700 + d.k) }|await h|c.add(715)
val h = spawn("t") { return shared D(c, 1) }|await h|c.add(715)
spawn("t") { return D(c, 1) }|c.add(715)
val h = spawn("t") { return D(c, 1) }|await h|c.add(715)
val h = spawn("t") { return D(c, 1) }|val n = (await h).k|c.add(715)
if true { val h = spawn("t") { return D(c, 1) }|c.add(715) }|c.add(716)
val m = Mutex(D(c, 1))|val n = m.lock().get().k + num(c, 3)|c.add(715)
val m = Mutex(D(c, 1))|if true { val g = m.lock()|g.set(D(c, 2))|c.add(700) }|c.add(715)
val q: Channel[D] = Channel[D](2)|q.send(D(c, 1))|c.add(715)|val r = q.recv()|c.add(716)
val q: Channel[D] = Channel[D](2)|q.send(D(c, 1))|c.add(715)
val q: Channel[shared D] = Channel[shared D](2)|val a = shared D(c, 1)|q.send(a)|c.add(715)
var a = D(c, 1)|a = mk(c, 2)|c.add(715)
val a = mk(c, 1)|val c2 = a.copy()|c.add(715)
val a = U(c, 1)|val c2 = [a.take()]|c.add(715)
var a = U(c, 1)|a = U(c, 2)|c.add(715)
var h = H(D(c, 1), D(c, 2))|h = H(h.e, D(c, 5))|c.add(715)
var x: [[D]] = [[D(c, 1)], [D(c, 2), D(c, 3)]]|c.add(715)
var x: [[D]] = [[D(c, 1)]]|x[0].push(D(c, 2))|c.add(715)
var x: Map[Int, [D]] = Map()|x.put(1, [D(c, 1), D(c, 2)])|c.add(715)
val e = En.Has(D(c, 1))|match e {| En.Has(d) -> { c.add(709) }| else -> {}|}|c.add(715)
val e = En.Two(D(c, 1), D(c, 2))|match e {| En.Two(x, y) -> { c.add(709 + x.k + 7 * y.k) }| else -> {}|}|c.add(715)
val e = En.Two(D(c, 1), D(c, 2))|match e {| En.Two(x, y) -> { c.add(709 + x.k) }| else -> {}|}|c.add(715)
match En.Two(D(c, 1), D(c, 2)) {| En.Two(x, y) -> { c.add(709 + x.k) }| else -> {}|}|c.add(715)
match En.Has(D(c, 1)) {| En.No -> { c.add(709) }| else -> { c.add(701) }|}|c.add(715)
for k in range(1) { match En.Has(D(c, 1)) {| En.Has(d) -> { c.add(709 + d.k)| break }| else -> {}|} }|c.add(715)
val h = spawn("t") { return D(c, 1) }|val n = idn((await h).k) + num(c, 3)|c.add(715)
val h = spawn("t") { return D(c, 1) }|val n = (await h).n() + num(c, 3)|c.add(715)
val n = rk(c, 1)|c.add(715)
val x = rd(c, 1)|c.add(715)
rd(c, 1)|c.add(715)
val x = mk(c, D(c, 1).k)|c.add(715)
mk(c, D(c, 1).k)|c.add(715)
var a = D(c, 5)|a = mk(c, D(c, 1).k)|c.add(715)
val n = shu(shared U(c, 1)) + num(c, 3)|c.add(715)
val n = (shared U(c, 1)).k + num(c, 3)|c.add(715)
val us = [U(c, 1), U(c, 2)]|c.add(715)
val n = [U(c, 1), U(c, 2)].len() + num(c, 3)|c.add(715)
val n = mm(c).len() + num(c, 3)|c.add(715)
val n = mm(c).get(1).k + num(c, 3)|c.add(715)
val n = XD(c, 1).d.k + num(c, 3)|c.add(715)
val n = XD(c, 1).xs[0].k + num(c, 3)|c.add(715)
val n = see(XD(c, 1).xs[0]) + num(c, 3)|c.add(715)
val n = XD(c, 1).ks[0] + num(c, 3)|c.add(715)
val n = idn(XD(c, 1).ks[0]) + num(c, 3)|c.add(715)
val n = XD(c, 1).xs.len() + num(c, 3)|c.add(715)
val n = XD(c, 1).xs[0].n() + num(c, 3)|c.add(715)
val x = XD(c, 1).d|c.add(715)
val x = XD(c, 1).xs[0]|c.add(715)
val o = opt(c, 1)|val n = if_(o) + num(c, 3)|c.add(715)
var m: Map[Int, Int] = Map()|m.put(D(c, 1).k, num(c, 3))|c.add(715)
var m: Map[Int, D] = Map()|m.put(see(D(c, 1)), D(c, num(c, 3)))|c.add(715)
var ds = [D(c, 1)]|val d = ds.get(0)|val e = d|c.add(715)
if num(c, 1) > 0 { val (x, y) = (D(c, 1), D(c, 2))|c.add(705) }|c.add(715)
var a = shared D(c, 1)|if num(c, 1) > 0 { val c2 = a|a = shared D(c, 2)|c.add(705) }|c.add(715)
val x = mkl(c, 1).filter(func(d: D) -> Bool { return d.k > 1 })|c.add(715)
val x = mkl(c, 1).map(func(d: D) -> Int { return d.k })|c.add(715)
val x = mkl(c, 1).map(func(d: D) -> D { return D(c, d.k + 5) }).filter(func(d: D) -> Bool { return d.k > 6 })|c.add(715)
val x = [shared D(c, 1)].map(func(d: shared D) -> shared D { return d })|c.add(715)
val x = mksh(c, 1)|val y = [x, mksh(c, 2), x]|c.add(715)
var y = [mksh(c, 1), mksh(c, 2)]|y[0] = y[1]|c.add(715)|y[1] = mksh(c, 3)|c.add(716)
val s: Set[Int] = Set()|val n = see(D(c, 1)) + s.len() + num(c, 3)|c.add(715)
val c2 = K(D(c, 1)).d.copy()|c.add(715)
var o: D? = null|c.add(715)|o = D(c, 1)|c.add(716)
var o: shared D? = null|if num(c, 1) > 0 { val h = mksh(c, 1)|o = h|c.add(705) }|c.add(715)|o = null|c.add(716)
var x: [[D]] = [[D(c, 1)], [D(c, 2), D(c, 3)]]|x[0] = [D(c, 4)]|c.add(715)
var x: [[D]] = [[D(c, 1)], [D(c, 2), D(c, 3)]]|x.clear()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.clear()|c.add(715)
var ds = [D(c, 1), D(c, 2)]|ds.pop()|ds.push(D(c, 3))|c.add(715)
val i: Sh = S1(c, 1)|match i {| S1(x) -> { c.add(709 + x.k) }|}|c.add(715)
val b2 = opt(c, 1) == null|c.add(715)
val n = two(c, H(D(c, 1), D(c, 2)).e.k, num(c, 3)) * see(D(c, 4)) + num(c, 5)|c.add(715)
val q = K(H(D(c, 1), D(c, 2)).e)|c.add(715)
val g = M1.lock()|val n = see(D(c, 1)) + num(c, 3)|c.add(715)
var xs = [4, 5, 6]|xs.insert(D(c, 1).k, num(c, 3))|c.add(715)
var xs = [4, 5, 6]|xs.set(D(c, 1).k, num(c, 3))|c.add(715)
var xs = [4, 5, 6]|val z = xs.contains(D(c, 5).k)|c.add(715)
var xs = [4, 5, 6]|xs.push(D(c, 1).k + num(c, 3))|c.add(715)
var m: Map[Int, Int] = Map()|m.put(1, 7)|val n = m.get(D(c, 1).k) + num(c, 3)|c.add(715)
var m: Map[Int, Int] = Map()|m.put(1, 7)|if m.has(D(c, 1).k) and num(c, 3) > 0 { c.add(705) }|c.add(715)
var m: Map[Int, Int] = Map()|m.put(num(c, 1), idn(D(c, 1).k))|c.add(715)
val q: Channel[Int] = Channel[Int](2)|q.send(D(c, 1).k)|val n = q.recv() + num(c, 3)|c.add(715)
val q: Channel[D] = Channel[D](2)|q.send(D(c, 1))|q.send(D(c, 2))|c.add(715)
val q: Channel[D] = Channel[D](2)|q.send(D(c, 1))|val n = q.recv().k + num(c, 3)|c.add(715)
mkp(c, D(c, 1).k)|c.add(715)
val x = mkp(c, D(c, 1).k)|c.add(715)
var a = D(c, 3)|a = mkp(c, D(c, 1).k)|c.add(715)
val n = mkp(c, D(c, 1).k).k + num(c, 3)|c.add(715)
val n = see(mkp(c, D(c, 1).k)) + num(c, 3)|c.add(715)
val x = K(mkp(c, D(c, 1).k))|c.add(715)
var ds = [D(c, 1)]|ds.push(mkp(c, D(c, 2).k))|c.add(715)
var ds = [D(c, 1)]|ds[0] = mkp(c, D(c, 2).k)|c.add(715)
val d = D(c, 1)|val f = func() -> Int { return d.k }|val g = f|c.add(715 + g())
val d = shared D(c, 1)|var fs: [func() -> Int] = []|if num(c, 1) > 0 { val f = func() -> Int { return d.k }|fs.push(f)|c.add(705) }|c.add(715)|fs.clear()|c.add(716)
var fs: [func() -> Int] = []|if num(c, 1) > 0 { val d = D(c, 1)|fs.push(func() -> Int { return d.k })|c.add(705) }|c.add(715)|fs.clear()|c.add(716)
var fs: [func() -> Int] = []|if num(c, 1) > 0 { val d = shared D(c, 1)|fs.push(func() -> Int { return d.k })|c.add(705) }|c.add(715)|fs.clear()|c.add(716)
val d = D(c, 1)|val n = [1, 2].map(func(k: Int) -> Int { return d.k + k }).len() + num(c, 3)|c.add(715)
val d = D(c, 1)|val f = func() -> Int { return d.k }|val h = [f, f]|c.add(715)
val d = D(c, 1)|if num(c, 1) > 0 { val f = func() -> Int { return d.k }|c.add(705 + f()) }|c.add(715)
val h = adder(D(c, 1))|c.add(715 + h())
val n = adder(D(c, 1))() + num(c, 3)|c.add(715)
var f = adder(D(c, 1))|f = adder(D(c, 2))|c.add(715 + f())
var m: Map[Int, func() -> Int] = Map()|m.put(1, adder(D(c, 1)))|val f = m.get(1)|m.clear()|c.add(715 + f())
var m: Map[Int, func() -> Int] = Map()|m.put(1, adder(D(c, 1)))|val n = m.get(1)() + num(c, 3)|c.add(715)
val i: [Sh] = [S1(c, 1), S1(c, 2)]|for x in i { c.add(714 + x.id()) }|c.add(715)
val n = see(D(c, 1).copy()) + num(c, 3)|c.add(n)
'''

# Accepted though the turns race: the order is not said by the language, or
# the end of the value is not followed.
LEFT = r'''
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(2, D(c, 2))|c.add(715)
val x = heap D(c, 1)|c.add(715)|free x|c.add(716)
val n = abs(D(c, 1).k) + num(c, 3)|c.add(n)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(2, D(c, 2))|for (k, v) in m { c.add(714 + v.k) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(2, D(c, 2))|for v in m.values() { c.add(714 + v.k) }|c.add(715)
var m: Map[Int, D] = Map()|m.put(1, D(c, 1))|m.put(2, D(c, 2))|for k in m.keys() { c.add(714 + k) }|c.add(715)
val n = [U(c, 1), U(c, 2)][1].k + num(c, 3)|c.add(715)
val d = D(c, 1)|val e = D(c, 2)|val f = func() -> Int { return d.k + e.k }|c.add(715 + f())
var d = D(c, 1)|val f = func() -> Int { return d.k }|c.add(715 + f())
'''


def lines(text):
    return [x for x in text.split("\n") if x.strip()]


def run(cmd, timeout=300):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def functions(shapes):
    out = []
    for k, s in enumerate(shapes):
        out.append("func fff%d(c: shared Log) {\n%s\n}\n" % (k, "\n".join("    " + x for x in s.split("|"))))
    return "".join(out)


def numbers(ironc, workdir, shapes, name="ends", head=HEAD):
    """What each shape comes to when it is run; None and the reason when the
    program does not build."""
    path = os.path.join(workdir, name + ".iron")
    with open(path, "w") as f:
        f.write(head + functions(shapes))
        for k in range(len(shapes)):
            f.write("func nnn%d() {\n    val c = shared Log()\n    fff%d(c)\n    println(\"N%d={c.n}\")\n}\n" % (k, k, k))
        f.write("func main() {\n%s}\n" % "".join("    nnn%d()\n" % k for k in range(len(shapes))))
    exe = os.path.join(workdir, name)
    b = run([ironc, "build", "--borrow-check=off", path, "-o", exe])
    if b.returncode:
        return None, b.stdout + b.stderr
    r = run([exe])
    got = {int(k): int(n) for k, n in re.findall(r"N(\d+)=(-?\d+)", r.stdout)}
    if r.returncode or len(got) != len(shapes):
        return None, "exit %d after %d shapes: %s" % (r.returncode, len(got), r.stderr[-500:])
    return got, ""


def refused(ironc, workdir, shapes, got, race, name="ends", head=HEAD):
    """The shapes that are refused, by their number; None when the check fails
    in another way."""
    path = os.path.join(workdir, "%s_%s.iron" % (name, "race" if race else "own"))
    right, wrong = ("i / 4", "i") if race else ("i", "i / 4")
    with open(path, "w") as f:
        f.write(head + functions(shapes))
        for k in range(len(shapes)):
            f.write("val P%d: [shared Page] = [shared Page(), shared Page()]\n"
                    "func ttt%d(i: Int) {\n    val c = shared Log()\n    fff%d(c)\n"
                    "    if c.n == %d { hit(P%d[%s]) } else { hit(P%d[%s]) }\n}\n"
                    "func ggg%d() {\n    for i in range(2) parallel { ttt%d(i) }\n}\n" % (k, k, k, got[k], k, right, k, wrong, k, k))
        f.write("func main() {\n    ggg0()\n}\n")
    r = run([ironc, "check", "--borrow-check=off", path])
    text = r.stdout + r.stderr
    codes = set(re.findall(r"error\[(E\d+)\]", text))
    if r.returncode not in (0, 1) or codes - {"E0380"}:
        return None, "".join(x + "\n" for x in text.split("\n") if "error" in x)[:2000]
    return {int(k) for k in re.findall(r"writes the global `P(\d+)`", text)}, ""


def judge(ironc, workdir, name, head, shapes, left):
    """What is wrong with these shapes, a line for each."""
    shapes = shapes + left
    got, why = numbers(ironc, workdir, shapes, name, head)
    if got is None:
        return ["the shapes do not run: " + why]
    own, why = refused(ironc, workdir, shapes, got, False, name, head)
    race, why2 = refused(ironc, workdir, shapes, got, True, name, head)
    if own is None or race is None:
        return [why or why2]
    bad = []
    for k, s in enumerate(shapes):
        known = k >= len(shapes) - len(left)
        if k in own:
            bad.append("followed wrongly (a correct program is refused): " + s)
        elif k not in race and not known:
            bad.append("not followed: " + s)
        elif k in race and known:
            bad.append("followed now, take it out of the shapes that are left: " + s)
    return bad


def main():
    ironc, workdir = os.path.abspath(sys.argv[1]), sys.argv[2]
    jobs = int(sys.argv[3][2:]) if len(sys.argv) > 3 else 1
    os.makedirs(workdir, exist_ok=True)
    groups = [("ends", HEAD, lines(SHAPES), lines(LEFT))]
    groups += [("more%d" % k, HEAD + head, lines(shapes), lines(left)) for k, (head, shapes, left) in enumerate(MORE)]
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        bad = [b for x in pool.map(lambda g: judge(ironc, workdir, g[0], *g[1:]), groups) for b in x]
    for b in bad:
        print(b)
    print("turn_end_matrix %s: %d shapes followed, %d left, %d wrong"
          % ("FAILED" if bad else "OK", sum(len(g[2]) for g in groups), sum(len(g[3]) for g in groups), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
