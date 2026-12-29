#!/usr/bin/env python3
"""The matrix of #3835 and #3849: what a turn of a parallel `for` writes is up to a
value that it reads: from a lock, an atomic, a channel, a global or an
object behind an interface.

    race   two turns can be at one write at once. E0380 in every mode, a
           build without the checker too.
    own    they cannot: accepted without the checker, run, and the writes
           are counted.

Usage: turn_state_matrix.py IRONC [--jobs N] [--no-run] [--only REGEX] [--emit DIR]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = """import atomic
import channel

object Page {
    var n: Int
    var id: Int
    init(id: Int) {
        self.n = 0
        self.id = id
    }
    func hit() { self.n += 1 }
}
object Safe {
    val m: Mutex[Int]
    val k: Int
    init(k: Int) {
        self.m = Mutex(0)
        self.k = k
    }
}
interface Loud { readonly func shout() }
object Horn impl Loud {
    val k: Int
    readonly func shout() { bump() }
}
object Calm impl Loud {
    val k: Int
    readonly func shout() {}
}
val page = shared Page(0)
val pages: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3),
                            shared Page(4), shared Page(5), shared Page(6), shared Page(7)]
val same = page
val PERM = [0, 1, 0, 1, 2, 3, 2, 3]
val OWN = [7, 6, 5, 4, 3, 2, 1, 0]
val M = Mutex(0)
val A = Mutex(0)
val B = Mutex(0)
val ROOM = RWLock(0)
val FREE = Mutex(1)
val TWO = Mutex(2)
val x = shared Safe(1)
val y = shared Safe(2)
val z = x
val safes: [shared Safe] = [shared Safe(0), shared Safe(1)]
val horn: Loud = Horn(1)
val calm: Loud = Calm(1)
var CUR = shared Mutex(0)
val COUNT = AtomicInt.new(0)
val FLAG = AtomicBool.new(false)
val WIDE: Channel[Int] = Channel[Int](100)
val ONE: Channel[Int] = Channel[Int](1)
func bump() { page.hit() }
func put(p: shared Page) { p.hit() }
func count(m: Mutex[Int]) -> Int {
    val g = m.lock()
    val n = g.get()
    g.set(n + 1)
    return n
}
func enter(m: Mutex[Int]) -> Bool {
    val g = m.lock()
    if g.get() > 0 {
        g.set(g.get() - 1)
        return true
    }
    return false
}
func leave(m: Mutex[Int]) {
    val g = m.lock()
    g.set(g.get() + 1)
}
func total() -> Int {
    var n = page.n
    for p in pages { n += p.n }
    return n
}
"""

# name -> (declarations, body of the turn, statements of `main` before the loop)
RACES = {
    # What a lock holds, and a turn changes.
    "lock equal": ("", "if M.lock().get() == 0 { bump() }\nM.lock().set(1)"),
    "lock modulo": ("", "if M.lock().get() % 2 == 0 { bump() }\nM.lock().set(i)"),
    "lock asked, set, then used": ("", "val k = M.lock().get()\nM.lock().set(1)\nif k == 0 { bump() }"),
    "lock another turn sets": ("", "if M.lock().get() == 1 { bump() }\nM.lock().set(1)"),
    "read guard asked": ("", "if ROOM.read().get() == 0 { bump() }\nROOM.write().set(1)"),
    "count that starts again": ("", "val k = count(M)\nif k % 2 == 0 { bump() }"),
    "element by a count": ("", "put(pages[count(M) % 2])"),
    "two places": ("", "if enter(TWO) {\n    bump()\n    leave(TWO)\n}"),
    "place given back too early": ("", "if enter(FREE) {\n    leave(FREE)\n    bump()\n}"),
    "lock set before the loop": ("", "if M.lock().get() == 0 { bump() }\nM.lock().set(1)", "M.lock().set(0)"),
    "lock of a list of numbers": ("val WORK = Mutex([1, 1])", "if WORK.lock().get()[0] == 1 { bump() }\nWORK.lock().set([0, 0])"),
    # Which lock it is.
    "two handles": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = y.m.lock()\n    bump()\n}"),
    "elements of a list": ("", "val g = safes[i % 2].m.lock()\nbump()"),
    "a handle and a lock": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = A.lock()\n    bump()\n}"),
    "exchanged lock": ("", "var prev = CUR\nval own = shared Mutex(0)\nif true {\n    val g = A.lock()\n    prev = CUR\n    CUR = own\n}\nval h = prev.lock()\nbump()"),
    "own lock handed on": ("", "val own = shared Mutex(1)\nif true {\n    val g = A.lock()\n    CUR = own\n}\nif own.lock().get() == 1 { bump() }"),
    # Behind an interface.
    "interface, two locks": ("", "if i % 2 == 0 {\n    val g = A.lock()\n    horn.shout()\n} else {\n    val g = B.lock()\n    horn.shout()\n}"),
    "interface of the turn": ("", "val h: Loud = Horn(i)\nif i % 2 == 0 {\n    val g = A.lock()\n    h.shout()\n} else {\n    val g = B.lock()\n    h.shout()\n}"),
    "interface given": ("func go(h: Loud) { h.shout() }", "if M.lock().get() == 0 { go(horn) }\nM.lock().set(1)"),
    # What a global holds.
    "element by a flag": ("", "if page.id == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }"),
    "element by a flag that changes": ("", "if page.id == i % 2 { put(pages[i / 2]) } else { put(pages[i % 2]) }", "page.id = i0()"),
    "element by a list": ("", "put(pages[PERM[i]])"),
    "element by its number": ("", "for p in pages { if p.id == i % 2 { put(p) } }"),
    "second name": ("", "if i % 2 == 0 { put(page) } else { put(same) }"),
    # Atomics and channels.
    "after an atomic": ("", "val c = COUNT.add(1)\nput(pages[i % 2])"),
    "atomic asked": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }\nCOUNT.set(1)"),
    "atomic that main puts back": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }\nCOUNT.set(1)", "COUNT.set(0)"),
    "atomic beside an enum": ("enum State {\n    Idle,\n    Busy(Int)\n}\nval OTHER = Mutex(State.Idle)", "if COUNT.add(1) > 0 { put(pages[i % 2]) }"),
    "atomic claimed twice": ("", "if FLAG.compare_and_set(false, true) {\n    FLAG.set(false)\n    bump()\n}"),
    "after a channel": ("", "WIDE.send(1)\nput(pages[i % 2])"),
    "element by a channel": ("", "WIDE.send(0)\nval k = WIDE.recv()\nput(pages[k])"),
    # Later, or through a list, a map or a view.
    "deferred": ("func step(i: Int) {\n    defer put(pages[i % 2])\n}", "step(i)"),
    "deferred past its lock": ("func step(i: Int) {\n    defer bump()\n    if true { val g = A.lock() }\n}", "step(i)"),
    "insert": ("", "var xs: [shared Page] = [pages[i]]\nxs.insert(0, page)\nput(xs[0])"),
    "pop": ("", "var xs: [shared Page] = [pages[i], page, pages[i]]\nval q = xs.pop()\nval p = xs.pop()\nput(p)"),
    "sort": ("", "var xs = [9, i % 2]\nxs.sort()\nput(pages[xs[0]])"),
    "reverse": ("", "var xs = [i, 9, i % 2]\nxs.reverse()\nput(pages[xs[0]])"),
    "map of names": ("", 'var m: Map[String, Int] = Map()\nm.put("a", i % 2)\nm.put("b", i)\nval v = m.get("a")\nif v != null { put(pages[v]) }'),
    "view": ("func step(v: View[shared Page], i: Int) { put(v[i % 2]) }", "step(pages.view(), i)"),
    # Through a slice, a view, the stages of a list, a table, a type test or a
    # `try` (#3849).
    "slice": ("", "val two = pages[0..2]\nput(two[i % 2])"),
    "slice to the end": ("", "val rest = pages[6..]\nput(rest[i % 2])"),
    "slice of a slice": ("", "put(pages[1..7][2..4][i % 2])"),
    "slice declared": ("val FEW = pages[0..2]", "put(FEW[i % 2])"),
    "slice of a view": ("", "put(pages.view().slice(0, 2)[i % 2])"),
    "slice of a view given": ("func step(v: View[shared Page], i: Int) { put(v.slice(1, 3)[i % 2]) }", "step(pages.view().slice(2, 6), i)"),
    "loop over a view": ("", "for p in pages.view() { put(p) }"),
    "loop over a part of a view": ("", "for p in pages.view().slice(i % 4, 5) { put(p) }"),
    "number of a view": ("", "var ks = [0, 0, 0]\nks.view_mut().slice(1, 3).fill(i % 2)\nput(pages[ks[2]])"),
    "loop over a view, by a lock": ("", "for p in pages.view() { if M.lock().get() == 0 { put(p) } }\nM.lock().set(1)"),
    "forEach": ("", "val ks = [i % 2]\nks.forEach(func(k: Int) { put(pages[k]) })"),
    "forEach of a global": ("", "pages.forEach(func(p: shared Page) { put(p) })"),
    "forEach of a function": ("", "pages.forEach(put)"),
    "forEach after a lock": ("", "val ks = [i % 2]\nks.forEach(func(k: Int) {\n    if true { val g = A.lock() }\n    put(pages[k])\n})"),
    "map of a list": ("", "val ks = [i, i + 2].map(func(k: Int) -> Int { return k % 2 })\nput(pages[ks[1]])"),
    "filter": ("", "val ks = [i + 5, i % 2].filter(func(k: Int) -> Bool { return k < 2 })\nput(pages[ks[0]])"),
    "filter of handles": ("", "pages.filter(func(p: shared Page) -> Bool { return p.id < 2 }).forEach(func(p: shared Page) { put(p) })"),
    "reduce": ("", "put(pages[[i, 1 - i].reduce(0, func(a: Int, k: Int) -> Int { return a + k })])"),
    "sum and contains": ("", "if [i, 9].contains(9) { put(pages[[i, 1 - i].sum()]) }"),
    "taken out of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nm.put(2, i % 2)\nm.remove(1)\nput(pages[m.get(2)])"),
    "taken as a whole": ("", "var xs = [i % 2]\nval ys = xs.take()\nvar m: Map[Int, Int] = Map()\nm.put(1, ys[xs.len()])\nval n = m.take()\nput(pages[n.get(1)])"),
    "found in a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nif not m.has(2) and m.len() == 1 { put(pages[m.get_or(2, i % 2)]) }"),
    "keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i % 2, i)\nfor k in m.keys() { put(pages[k]) }"),
    "entries": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nfor (k, v) in m { put(pages[v]) }"),
    "set": ("", "var s: Set[Int] = Set()\ns.add(1)\nif not s.add(1) {\n    for k in s { put(pages[k]) }\n}"),
    "type test": ("", "if horn is Horn { put(pages[i % 2]) }"),
    "type test, a field of it": ("", "if horn is Horn { put(pages[(i % 2) * horn.k]) }"),
    "type test of the turn": ("", "val h: Loud = Horn(i)\nif not (h is Calm) { put(pages[i % 2]) }"),
    "match on an interface": ("", "match calm {\n    Horn(h) -> { put(pages[i]) }\n    Calm(c) -> { put(pages[(i % 2) * c.k]) }\n}"),
    "match on a changed interface": ("var LOUD: Loud = Horn(1)", "match LOUD {\n    Horn -> { put(pages[i % 2]) }\n    Calm -> { put(pages[i / 2]) }\n}", "LOUD = Calm(2)"),
    "number of a string": ("", 'put(pages["abc"[1..3].len() - 2 + i % 2])'),
    "beside a heap object": ("", "val p = heap Page(0)\nput(pages[i % 2])\nfree p"),
    "try": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Ok(i % 2) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[k])\n    return Result.Ok(k)\n}", "val r = step(i)"),
    "try that returns": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Err(Bad.No) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    defer put(pages[i % 2])\n    return Result.Ok(try odd(i))\n}", "val r = step(i)"),
}

# ... and the count of the writes.
OWN = {
    "first by a lock": ("", "var mine = false\nif true {\n    val g = M.lock()\n    if g.get() == 0 {\n        g.set(1)\n        mine = true\n    }\n}\nif mine { bump() }", 1),
    "count": ("", "if count(M) == 0 { bump() }", 1),
    "last by a count": ("", "if count(M) == 7 { bump() }", 1),
    "count that ends before it starts again": ("", "if count(M) % 64 == 0 { bump() }", 1),
    "element by a count": ("", "put(pages[count(M)])", 8),
    "one place": ("", "if enter(FREE) {\n    bump()\n    leave(FREE)\n}", None),
    "one place, waited for": ("", "while not enter(FREE) {}\nbump()\nleave(FREE)", 8),
    "two places, two pages": ("", "if enter(FREE) { put(pages[0]) } elif enter(FREE) { put(pages[1]) }", 1),
    "one lock by two names": ("", "if i % 2 == 0 {\n    val g = x.m.lock()\n    bump()\n} else {\n    val g = z.m.lock()\n    bump()\n}", 8),
    "one lock by a name of the turn": ("", "val s = if_even(i)\nval g = s.m.lock()\nbump()", 8, "func if_even(i: Int) -> shared Safe {\n    if i % 2 == 0 { return x }\n    return z\n}"),
    "one element of a list": ("", "val g = safes[i % 1].m.lock()\nbump()", 8),
    "a page for each lock": ("", "val g = safes[i % 2].m.lock()\nput(pages[i % 2])", 8),
    "own lock handed on and closed": ("", "val own = shared Mutex(1)\nif true {\n    val g = A.lock()\n    CUR.lock().set(0)\n    CUR = own\n}\nval h = own.lock()\nif h.get() == 1 { bump() }", None),
    "interface, one lock": ("", "val g = A.lock()\nhorn.shout()", 8),
    "interface that writes nothing": ("", "if i % 2 == 0 {\n    val g = A.lock()\n    calm.shout()\n} else {\n    val g = B.lock()\n    calm.shout()\n}", 0),
    "element by a list": ("", "put(pages[OWN[i]])", 8),
    "element by its number": ("", "for p in pages { if p.id == i { put(p) } }", 8),
    "element by a flag, both its own": ("", "if page.id == i % 2 { put(pages[i]) } else { put(pages[7 - (7 - i)]) }", 8),
    "handed from turn to turn": ("", "while M.lock().get() != i {}\nbump()\nM.lock().set(i + 1)", 8),
    "first by an atomic": ("", "if COUNT.add(1) == 1 { bump() }", 1),
    "element by an atomic": ("", "put(pages[COUNT.add(1) - 1])", 8),
    "claimed": ("", "if FLAG.compare_and_set(false, true) { bump() }", 1),
    "claimed and let go": ("", "while not FLAG.compare_and_set(false, true) {}\nbump()\nFLAG.set(false)", 8),
    "channel of one": ("", "ONE.send(1)\nbump()\nval k = ONE.recv()", 8),
    "element by a channel": ("", "WIDE.send(i)\nput(pages[WIDE.recv()])", 8),
    "deferred under the lock": ("func step(i: Int) {\n    val g = A.lock()\n    defer bump()\n}", "step(i)", 8),
    "deferred, its own": ("func step(i: Int) {\n    defer put(pages[i])\n}", "step(i)", 8),
    "insert": ("", "var xs: [shared Page] = [page]\nxs.insert(0, pages[i])\nput(xs[0])", 8),
    "pop": ("", "var xs: [shared Page] = [page, pages[i]]\nval p = xs.pop()\nput(p)", 8),
    "sort": ("", "var xs = [9, i]\nxs.sort()\nput(pages[xs[0]])", 8),
    "map of names": ("", 'var m: Map[String, Int] = Map()\nm.put("a", i % 2)\nm.put("b", i)\nval v = m.get("b")\nif v != null { put(pages[v]) }', 8),
    "view": ("func step(v: View[shared Page], i: Int) { put(v[i]) }", "step(pages.view(), i)", 8),
    "free places that main sets": ("val LATER = Mutex(0)", "if enter(LATER) {\n    bump()\n    leave(LATER)\n}", None, "", "LATER.lock().set(1)"),

    # As in RACES, each with what is its own (#3849).
    "slice": ("", "val rest = pages[0..8]\nput(rest[i])", 8),
    "slice of a slice": ("", "put(pages[i..][0..1][0])", 8),
    "slice declared": ("val FEW = pages[0..4]", "if i < 4 { put(FEW[i]) } else { put(pages[4..8][i - 4]) }", 8),
    "slice is a copy": ("", "var xs = [i, 0]\nval ys = xs[0..2]\nxs[0] = i % 2\nput(pages[ys[0]])", 8),
    "slice of a view": ("", "put(pages.view().slice(i, i + 1)[0])", 8),
    "loop over a part of a view": ("", "for p in pages.view().slice(i, i + 1) { put(p) }", 8),
    "written through a view": ("", "var ks = [0, 0, 0]\nks.view_mut().slice(1, 3)[1] = i\nput(pages[ks[2]])", 8),
    "copied through a view": ("", "var ks = [i, 0, 0]\nks.view_mut().slice(1, 3).copy_from(ks.view().slice(0, 1))\nput(pages[ks[1]])", 8),
    "loop over a view under a lock": ("", "for p in pages.view() {\n    val g = A.lock()\n    put(p)\n}", 64),
    "forEach": ("", "val ks = [i]\nks.forEach(func(k: Int) { put(pages[k]) })", 8),
    "forEach under a lock": ("", "pages.forEach(func(p: shared Page) {\n    val g = A.lock()\n    put(p)\n})", 64),
    "forEach, by an atomic": ("", "[1].forEach(func(k: Int) { if COUNT.add(k) == 1 { bump() } })", 1),
    "map and filter": ("", "val ks = [i + 1, i + 90].map(func(k: Int) -> Int { return k - 1 }).filter(func(k: Int) -> Bool { return k < 8 })\nput(pages[ks[0]])", 8),
    "filter of handles": ("", "pages.filter(func(p: shared Page) -> Bool { return p.id == i }).forEach(put)", 8),
    "forEach that changes what it reads": ("object Ctr {\n    var c: Int\n    init(c: Int) { self.c = c }\n}", "var cs = [Ctr(0)]\ncs.forEach(func(c: Ctr) {\n    cs[0].c = 1\n    if c.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }\n})", 8),
    "taken out of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i % 2)\nval gone = m.remove(1)\nif gone and not m.has(1) { put(pages[m.get_or(1, i)]) }", 8),
    "map that is a copy": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nval n = m.copy()\nm.remove(1)\nm.put(1, i % 2)\nput(pages[n.get(1)])", 8),
    "map changed in a call": ("func fill_up(var m: Map[Int, Int], i: Int) {\n    m.remove(1)\n    m.put(2, i)\n}", "var m: Map[Int, Int] = Map()\nm.put(1, 0)\nfill_up(m, i)\nif m.has(1) { put(pages[0]) }\nput(pages[m.get(2)])", 8),
    "taken as a whole": ("", "var xs = [i]\nval ys = xs.take()\nxs.push(i % 2)\nvar m: Map[Int, Int] = Map()\nm.put(1, ys[0])\nval n = m.take()\nm.put(1, 0)\nif m.len() == 1 and xs.len() == 1 { put(pages[n.get(1)]) } else { put(pages[0]) }", 8),
    "map asked in a call": ("func ask(m: Map[Int, Int]) { val f = m.find(5) }", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nask(m)\nif m.len() == 1 { put(pages[i]) } else { put(pages[0]) }", 8),
    "taken out of a copy of a map": ("", "var m: Map[Int, Int] = Map()\nm.put(1, i)\nvar c = m.copy()\nc.remove(1)\nif c.find(1) == null { put(pages[i]) } else { put(pages[0]) }", 8),
    "view of a part of `self` that is replaced": ("object In {\n    var fx: [Int; 2]\n    init(n: Int) { self.fx = [n, n] }\n}\nobject Out {\n    var a: In\n    init(n: Int) { self.a = In(n) }\n    func go(v: View[Int], i: Int) -> Int {\n        self.a.fx = [i, i]\n        return v[0]\n    }\n}\nfunc sum(v: View[Int], o: shared Out, i: Int) -> Int {\n    var t = 0\n    for z in v {\n        o.a = In(i)\n        t = z\n    }\n    return t\n}\nfunc now(o: shared Out, i: Int) -> Int {\n    o.a.fx = [i, i]\n    return 1\n}", "val o = shared Out(0)\nput(pages[o.go(o.a.fx.view().slice(0, 1), i)])\nput(pages[sum(o.a.fx.view().slice(0, 2), o, i)])\nput(pages[o.a.fx.view()[now(o, i)]])", 24),
    "vector": ("", "var v: [Int; <= 4] = [0]\nv.push(i)\nval w = v.view().slice(1, 2)\nput(pages[w[0]])\nput(pages[v.view().slice(0, 2)[1]])\nv.forEach(func(k: Int) { if k == i and k > 0 { put(pages[k]) } })", 23),
    "view of an array that is replaced": ("object Row {\n    var fx: [Int; 2]\n    init(n: Int) { self.fx = [n, 1] }\n}\nobject Rows {\n    var r: Row\n    init(n: Int) { self.r = Row(n) }\n}\nfunc first(v: View[Int], r: shared Row, i: Int) -> Int {\n    r.fx = [i, i]\n    return v[0]\n}\nfunc second(v: View[Int], r: shared Rows, i: Int) -> Int {\n    r.r = Row(i)\n    return v[0]\n}", "val r = shared Row(0)\nval q = shared Rows(0)\nput(pages[first(r.fx.view().slice(0, 1), r, i)])\nput(pages[first(r.fx.view(), r, i)])\nput(pages[second(q.r.fx.view(), q, i)])\nput(pages[second(q.r.fx.view().slice(0, 1), q, i)])", 32),
    "keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, i % 2)\nfor k in m.keys() { put(pages[k]) }", 8),
    "first of two keys": ("", "var m: Map[Int, Int] = Map()\nm.put(i, 0)\nm.put(i + 100, 0)\nfor k in m.keys() { if k < 8 { put(pages[k]) } }", 8),
    "set": ("", "var s: Set[Int] = Set()\ns.add(i)\ns.remove(i % 2 + 50)\nfor k in s { put(pages[k]) }", 8),
    "type test that fails": ("", "if horn is Calm { put(pages[i % 2]) }\nput(pages[i])", 8),
    "type that is never there": ("object Mute impl Loud {\n    val k: Int\n    readonly func shout() {}\n}\nvar LOUD: Loud = Horn(1)", "if LOUD is Mute { put(pages[i % 2]) } else { put(pages[i]) }", 8, "", "LOUD = Calm(2)"),
    "match on an interface": ("", "match horn {\n    Horn(h) -> { put(pages[i * h.k]) }\n    Calm -> { put(pages[i % 2]) }\n}", 8),
    "match on an interface that is replaced": ("", "var h: Loud = Horn(i)\nmatch h {\n    Horn(a) -> {\n        put(pages[a.k])\n        h = Calm(0)\n    }\n    Calm -> { put(pages[0]) }\n}\nif h is Horn { put(pages[0]) }", 8),
    "number of a string": ("", 'put(pages["abcdefgh"[0..i].len()])', 8),
    "number in a heap object": ("", "var p = heap Page(i)\np.id = i % 2\np.id = i\nput(pages[p.id])\nfree p", 8),
    "try": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] {\n    if i > 90 { return Result.Err(Bad.No) }\n    return Result.Ok(i)\n}\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[k])\n    return Result.Ok(k)\n}", "val r = step(i)", 8),
    "try that returns": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] { return Result.Err(Bad.No) }\nfunc step(i: Int) -> Result[Int, Bad] {\n    val k = try odd(i)\n    put(pages[i % 2])\n    return Result.Ok(k)\n}", "val r = step(i)", 0),
    "try under a lock": ("enum Bad { No }\nfunc odd(i: Int) -> Result[Int, Bad] {\n    if i % 2 == 0 { return Result.Err(Bad.No) }\n    return Result.Ok(i)\n}\nfunc step(i: Int) -> Result[Int, Bad] {\n    val g = A.lock()\n    defer bump()\n    return Result.Ok(try odd(i))\n}", "val r = step(i)\nval h = A.lock()\nbump()", 16),

    # What a declaration says is read out of its turn, so all that it reads
    # must be the same at any time.
    "count by an initializer": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nval FIRST = next(C)\nval SECOND = next(C)", "if SECOND == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "read after a change": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nfunc go(i: Int, k: Int) { if k == 0 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    C.c = 3\n    val k = C.c\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "read by a method after a change": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}\nval C = shared Ctr()\nfunc go(i: Int, k: Int) { if k == 0 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    C.c = 3\n    val k = C.get()\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "length after a change": ("func go(i: Int, k: Int) { if k == 2 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    val xs: shared [Int] = shared [1, 2]\n    xs.push(3)\n    val k = xs.len()\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "object that was replaced": ("object Two {\n    var p: shared Page\n    init() { self.p = shared Page(0) }\n}\nval H = shared Two()\nval OLD = H.p\nval NOW: [shared Two] = [H]\nval WAS: [shared Page] = [OLD]\nfunc pick(i: Int) -> shared Page {\n    if i == 0 { return WAS[i] }\n    if i == 1 { return NOW[i - 1].p }\n    return pages[i]\n}", "put(pick(i))", 6, "", "H.p = shared Page(0)"),
    # A guard may go elsewhere, and then what its lock holds changes there.
    "number taken through a guard": ("func claim(g: MutexGuard[Int]) -> Int {\n    val n = g.get()\n    g.set(n + 1)\n    return n\n}", "var n = 0\nif true {\n    val g = M.lock()\n    n = claim(g)\n}\nput(pages[n])", 8),
    "number taken through a `var` guard": ("", "var n = 0\nif true {\n    var g = M.lock()\n    n = g.get()\n    g.set(n + 1)\n}\nput(pages[n])", 8),
    "atomic by two names": ("val TWIN = COUNT", "TWIN.set(1)\nif COUNT.get() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "atomic by a map": ("var BY: Map[Int, AtomicInt] = Map()", "BY.get(1).set(1)\nif COUNT.get() == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8, "", "BY.put(1, COUNT)"),
    "atomic that main sets": ("", "if COUNT.get() == 0 { put(pages[i % 2]) }", 0, "", "COUNT.set(1)"),
    # The parameter is what was given, though the caller's value changes.
    "interface given while it changes": ("interface Cell {\n    func inc()\n    readonly func value() -> Int\n}\nobject CA impl Cell {\n    var v: Int\n    init(v: Int) { self.v = v }\n    func inc() { self.v += 1 }\n    readonly func value() -> Int { return self.v }\n}\nfunc both(var a: Cell, b: Cell) -> Int {\n    a.inc()\n    return b.value()\n}", "var h: Cell = CA(1)\nif both(h, h) == 2 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "pointer": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n    readonly func get() -> Int { return self.c }\n}\nfunc next(c: shared Ctr) -> Int {\n    c.c += 1\n    return c.c\n}", "var v = Ctr()\nval p: *Ctr = v\nv.c = 5\nif p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "length by a function after a change": ("func go(i: Int, k: Int) { if k == 2 { put(pages[i % 2]) } else { put(pages[i]) } }\nfunc again() {\n    val xs: shared [Int] = shared [1, 2]\n    xs.push(3)\n    val k = len(xs)\n    for i in range(8) parallel { go(i, k) }\n}", "put(pages[i])", 16, "", "again()"),
    "pointer in an object": ("object Ctr {\n    var c: Int\n    init() { self.c = 0 }\n}\nobject Hp { val p: *Ctr }", "var v = Ctr()\nval h = Hp(v)\nv.c = 5\nif h.p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "pointer to what is replaced": ("object Ctr {\n    var c: Int\n    init(c: Int) { self.c = c }\n}", "var v = Ctr(0)\nval p: *Ctr = v\nv = Ctr(5)\nif p.c == 0 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "only one, replaced in a call": ("nocopy object One { val c: Int }\nfunc both(n: One, var m: One) -> Int {\n    m = One(9)\n    return n.c\n}", "var n = One(1)\nif both(n, n) == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
    "copy block of a map": ("object Cp {\n    var c: Int\n    init(c: Int) { self.c = c }\n    copy { self.c += 100 }\n}", "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nif m.get(1).c == 1 { put(pages[i % 2]) } else { put(pages[i]) }", 8),
}


def indent(text, n):
    return "\n".join(" " * n + line if line else line for line in text.split("\n"))


def program(decls, body, before=""):
    return (HEAD + "func i0() -> Int { return 0 }\n" + (decls + "\n" if decls else "") +
            "func turn(i: Int) {\n%s\n}\nfunc main() {\n" % indent(body, 4) + (indent(before, 4) + "\n" if before else "") +
            '    for i in range(8) parallel { turn(i) }\n    println("{total()}")\n}\n')


def cells():
    out = []
    for name, c in RACES.items():
        out.append((name, "race", program(c[0], c[1], c[2] if len(c) > 2 else ""), None))
    for name, c in OWN.items():
        out.append((name, "own", program("\n".join(x for x in (c[0], c[3] if len(c) > 3 else "") if x), c[1],
                                         c[4] if len(c) > 4 else ""), c[2]))
    return out


def judge(args):
    ironc, tmp, i, (name, kind, src, count), run = args
    path = os.path.join(tmp, "s%d.iron" % i)
    with open(path, "w") as f:
        f.write(src)
    bad = []
    for mode in ("off", "on", "strict") if kind == "race" else ("off",):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=120)
        text = r.stdout + r.stderr
        codes = set(re.findall(r"error\[(E\d+)\]", text))
        if kind == "own" and r.returncode:
            bad.append("own %s: refused: %s" % (name, text[:500]))
        elif kind == "race" and mode == "off" and codes != {"E0380"}:
            bad.append("race %s (off): %s" % (name, text[:500] if codes else "accepted"))
        elif kind == "race" and not r.returncode:
            bad.append("race %s (%s): accepted" % (name, mode))
    if bad or kind == "race" or not run:
        return bad, 0
    exe = os.path.join(tmp, "s%d.out" % i)
    b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], capture_output=True, text=True, timeout=300)
    if b.returncode:
        return ["own %s: does not build: %s" % (name, (b.stdout + b.stderr)[:500])], 0
    r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    if r.returncode or (count is not None and r.stdout.strip() != str(count)):
        bad.append("own %s: printed %r, not %s (exit %d)" % (name, r.stdout[:80], count, r.returncode))
    return bad, 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--no-run", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--emit")
    a = ap.parse_args()
    table = [c for c in cells() if re.search(a.only, c[1] + " " + c[0])]
    if a.emit:
        os.makedirs(a.emit, exist_ok=True)
        for name, kind, src, _ in table:
            with open(os.path.join(a.emit, re.sub(r"\W+", "_", kind + " " + name) + ".iron"), "w") as f:
                f.write(src)
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            got = list(pool.map(judge, [(os.path.abspath(a.ironc), tmp, i, c, not a.no_run) for i, c in enumerate(table)]))
    bad = [b for x, _ in got for b in x]
    for b in bad:
        print(b)
    races = sum(1 for c in table if c[1] == "race")
    print("turn_state_matrix %s: %d races refused, %d ordered programs accepted, %d of them run, %d wrong"
          % ("FAILED" if bad else "OK", races, len(table) - races, sum(n for _, n in got), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
