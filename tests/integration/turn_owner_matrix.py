#!/usr/bin/env python3
"""Tasks that `main` started before a parallel `for`, and when each of them is waited for
(#4263). A task may run as late as its handle ends, so it matters who has the handle then, and
in which pool or group the task is. What the tasks did decides how many turns copy `b`, which
writes its page in a `copy` block. The borrow checker is off.

ALIVE     something still has the handle when `main` asks: the task may not have run.
ENDED     the handle ended before that, so it has run.
CREWS     pools, groups and tasks that start tasks. A pool takes its tasks in their order.

Usage: turn_owner_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import math
import time
import atomic
object Page {
    var n: Int
    var xs: [Int]
    init() {
        self.n = 0
        self.xs = [1, 2, 3]
    }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
'''
HANDLES = '''object J {
    var h: Task[Int]?
    var n: Int
    init() {
        self.h = null
        self.n = 0
    }
}
object K {
    val j: J
}
enum E {
    Has(J),
    No
}
func start(f: AtomicInt) -> Task[Int] {
    val t = spawn("s") {
        val x = f.add(1)
        return x
    }
    return t
}
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func let_go(t: Task[Int]) { }
func drop_j(j: J) { }
func put(var j: J, f: AtomicInt) { j.h = start(f) }
func put_shared(j: shared J, f: AtomicInt) { j.h = start(f) }
func give(f: AtomicInt) -> J {
    var j = J()
    j.h = start(f)
    return j.take()
}
func many(f: AtomicInt) -> [Task[Int]] {
    var l: [Task[Int]] = []
    l.push(start(f))
    l.push(start(f))
    return l.take()
}
func early(f: AtomicInt) -> Int {
    var j = J()
    j.h = start(f)
    if j.n == 0 { return 1 }
    return 2
}
'''
POOLS = '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func two(f: AtomicInt) -> Int {
    val h = spawn("i") {
        val x = f.add(1)
        return x
    }
    val g = spawn("j") {
        val x = f.add(1)
        return x
    }
    val y = f.get()
    val a = await h
    val b = await g
    return y
}
func in_pool(p: Pool, f: AtomicInt) -> Task[Int] {
    val t = spawn("s", p) {
        val x = f.add(1)
        return x
    }
    return t
}
'''
ALIVE = '''== enum
val e = E.Has(give(f))
== map that is asked
var m: Map[Int, J] = Map()
m.put(1, give(f))
val there = m.has(1)
== map keys
var m: Map[Int, J] = Map()
m.put(1, give(f))
for key in m.keys() { n = 0 }
== map other put
var m: Map[Int, J] = Map()
m.put(1, give(f))
m.put(2, J())
== map other removed
var m: Map[Int, J] = Map()
m.put(1, J())
m.put(2, give(f))
m.remove(1)
== map taken
var m: Map[Int, J] = Map()
m.put(1, give(f))
var l: [Map[Int, J]] = []
l.push(m.take())
== map that is counted
var m: Map[Int, J] = Map()
m.put(1, give(f))
val k = m.len()
== give
val j = give(f)
== give in var
var j = J()
j = give(f)
== many
val l = many(f)
== many popped
var l = many(f)
val a = l.pop()
val b = l.pop()
== put
var j = J()
put(j, f)
== put_shared
val j = shared J()
put_shared(j, f)
== K
var j = J()
j.h = start(f)
val k = K(j.take())
== list of J
var l: [J] = []
l.push(give(f))
== list of J two
var l: [J] = []
l.push(J())
l.push(give(f))
l.insert(0, J())
== inner taken out
var o = J()
if n == 0 {
    var i = J()
    i.h = start(f)
    if i.h != null { o.h = i.h.take() }
}
== inner moved out
var o = J()
if n == 0 {
    var i = J()
    i.h = start(f)
    o = i.take()
}
== shared out
var o = shared J()
if n == 0 {
    val i = shared J()
    i.h = start(f)
    o = i
}
== closure
val j = shared J()
j.h = start(f)
val g = func() -> Int { return j.n }
== round
var l: [Task[Int]] = []
for k in range(2) { l.push(start(f)) }
== round J
var l: [J] = []
for k in range(2) {
    var j = J()
    j.h = start(f)
    l.push(j.take())
}
== map
var m: Map[Int, J] = Map()
m.put(1, give(f))
== replaced keeps other
var a = J()
var b = J()
a.h = start(f)
if a.h != null { b.h = a.h.take() }
a.h = null
== number beside
var a = J()
a.h = start(f)
a.n = 3
== tuple
val p = (start(f), 1)
== two change places
var a = give(f)
var b = give(f)
if a.h != null {
    val t = a.h.take()
    if b.h != null { a.h = b.h.take() }
    b.h = t.take()
}
'''
ENDED = '''== map removed
var m: Map[Int, J] = Map()
m.put(1, give(f))
m.remove(1)
== map put over
var m: Map[Int, J] = Map()
m.put(1, give(f))
m.put(1, J())
== map cleared
var m: Map[Int, J] = Map()
m.put(1, give(f))
m.clear()
== map one of two removed
var m: Map[Int, J] = Map()
m.put(1, J())
m.put(2, give(f))
m.remove(2)
== map replaced
var m: Map[Int, J] = Map()
m.put(1, give(f))
m = Map()
== enum replaced
var e = E.Has(give(f))
e = E.No
== tuple replaced
var p = (give(f), 1)
p = (J(), 2)
== group of each round
for k in range(2) {
    val g = TaskGroup()
    spawn("w", g) { val z = f.add(1) }
}
== group of each round of a while
var k = 0
while k < 2 {
    val g = TaskGroup()
    spawn("w", g) { val z = f.add(1) }
    k += 1
}
== last of the rounds
var last = shared J()
for k in range(2) {
    val s = shared J()
    s.h = start(f)
    last = s
}
last = shared J()
== group of a counted loop
if n == 0 {
    val g = TaskGroup()
    for k in range(3) { spawn("w", g) { val z = f.add(1) } }
}
== pool of a counted loop
if n == 0 {
    val p = Pool("p", 1)
    for k in range(3) { spawn("w", p) { val z = f.add(1) } }
}
== give dropped
if n == 0 { val j = give(f) }
== give unnamed
give(f)
== give passed
drop_j(give(f))
== let go
let_go(start(f))
== moved in and let go
val t = start(f)
let_go(t.take())
== many dropped
if n == 0 { val l = many(f) }
== replaced
var j = J()
j.h = start(f)
j.h = null
== replaced by J
var j = J()
j.h = start(f)
j = J()
== replaced in list
var l = [J()]
l[0].h = start(f)
l[0] = J()
== inner takes
var o = J()
o.h = start(f)
if o.h != null { val i = o.h.take() }
== inner takes J
var o = J()
o.h = start(f)
if n == 0 { val i = o.take() }
== inner K
var o = J()
o.h = start(f)
if n == 0 { val i = K(o.take()) }
== inner list
var o = J()
o.h = start(f)
if n == 0 {
    var l: [J] = []
    l.push(o.take())
}
== inner insert
var o = J()
o.h = start(f)
if n == 0 {
    var l: [J] = []
    l.insert(0, o.take())
}
== inner shared
var o = J()
o.h = start(f)
if n == 0 { val s = shared o.take() }
== inner map
var o = J()
o.h = start(f)
if n == 0 {
    var m: Map[Int, J] = Map()
    m.put(1, o.take())
}
== shared both end
if n == 0 {
    val a = shared J()
    val b = a
    a.h = start(f)
}
== shared replaced
var o = shared J()
o.h = start(f)
o = shared J()
== shared in param
put_shared(shared J(), f)
== popped alone
var l = many(f)
l.pop()
l.pop()
== cleared
var l = many(f)
l.clear()
== list replaced
var l = many(f)
l = []
== awaited field
var j = J()
j.h = start(f)
if j.h != null { val x = await j.h.take() }
== round ends
for k in range(2) {
    var j = J()
    j.h = start(f)
}
== closure ends
if n == 0 {
    val j = shared J()
    j.h = start(f)
    val g = func() -> Int { return j.n }
}
== swap ends
var o = J()
if n == 0 {
    var i = J()
    i.h = start(f)
    if i.h != null { o.h = i.h.take() }
}
o.h = null
== match
var o = give(f)
if n == 0 {
    if o.h != null { let_go(o.h.take()) }
}
== return early
val q = early(f)
== two change places
var o = give(f)
if n == 0 {
    var i = give(f)
    if i.h != null {
        val t = i.h.take()
        if o.h != null { i.h = o.h.take() }
        o.h = t.take()
    }
}
o.h = null
== two change places, one ends
var o = J()
if n == 0 {
    var i = J()
    if i.h != null { o.h = i.h.take() }
    i.h = start(f)
}
'''
CREWS = '''== right pool1 second sees one
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 1 { n = 2 }
== race pool1 second sees two
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 2 { n = 2 }
== race pool1 first is later
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await a
if f.get() == 1 { n = 2 }
== race pool1 first is later both
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await a
if f.get() == 2 { n = 2 }
== right pool1 none
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await a
if f.get() == 0 { n = 2 }
== race pool1 two pools
val p = Pool("p", 1)
val o = Pool("o", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", o) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 1 { n = 2 }
== right pool2 third first
val p = Pool("p", 2)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val c = spawn("c", p) {
    val x = f.add(1)
    return x
}
val q = await c
if q == 1 { n = 2 }
== race pool2 third second
val p = Pool("p", 2)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val c = spawn("c", p) {
    val x = f.add(1)
    return x
}
val q = await c
if q == 2 { n = 2 }
== race pool3 third first
val p = Pool("p", 3)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val c = spawn("c", p) {
    val x = f.add(1)
    return x
}
val q = await c
if q == 1 { n = 2 }
== right pool1 interleaved
val p = Pool("p", 1)
val a = spawn("a", p) {
    val x = f.add(1)
    f.set(0)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 2 { n = 2 }
== race pool2 interleaved
val p = Pool("p", 2)
val a = spawn("a", p) {
    val x = f.add(1)
    f.set(0)
    return x
}
val b = spawn("b", p) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 2 { n = 2 }
== right unknown workers
val p = Pool("p", k)
val a = spawn("a", p) {
    val x = f.add(1)
    return x
}
val q = await a
if q == 2 { n = 2 }
== race group any
val g = TaskGroup()
val a = spawn("a", g) {
    val x = f.add(1)
    return x
}
val b = spawn("b", g) {
    val x = f.add(1)
    return x
}
val q = await b
if q == 1 { n = 2 }
== right group both
val g = TaskGroup()
val a = spawn("a", g) {
    val x = f.add(1)
    return x
}
val b = spawn("b", g) {
    val x = f.add(1)
    return x
}
val q = await b
val r = await a
if f.get() != 2 { n = 2 }
== race function in pool
val p = Pool("p", 1)
val h = in_pool(p, f)
if f.get() == 0 { n = 2 }
== right function in pool awaited
val p = Pool("p", 1)
val h = in_pool(p, f)
val q = await h
if f.get() == 0 { n = 2 }
== right function in pool order
val p = Pool("p", 1)
val h = in_pool(p, f)
val k = in_pool(p, f)
val q = await k
if q == 1 { n = 2 }
== right pool block after
if n == 0 {
    val p = Pool("p", 1)
    val h = in_pool(p, f)
}
if f.get() == 0 { n = 2 }
== right pool of outer, handle inner
val p = Pool("p", 1)
if n == 0 { val h = in_pool(p, f) }
if f.get() == 0 { n = 2 }
== race nested function zero
val q = two(f)
if q == 0 { n = 2 }
== race nested function two
val q = two(f)
if q == 2 { n = 2 }
== right nested function three
val q = two(f)
if q == 3 { n = 2 }
== right nested function after
val q = two(f)
if f.get() != 2 { n = 2 }
== race nested in task zero
val h = spawn("h") {
    val y = two(f)
    return y
}
val q = await h
if q == 0 { n = 2 }
== right nested in task after
val h = spawn("h") {
    val y = two(f)
    return y
}
val q = await h
if f.get() != 2 { n = 2 }
== race nested in task main reads
val h = spawn("h") {
    val y = two(f)
    return y
}
if f.get() == 1 { n = 2 }
== race nested unnamed
val h = spawn("h") {
    spawn("u") { val x = f.add(1) }
    return 1
}
val q = await h
if f.get() == 0 { n = 2 }
== right nested unnamed in group
if n == 0 {
    val g = TaskGroup()
    spawn("h", g) { val x = f.add(1) }
}
if f.get() == 0 { n = 2 }
== race nested three deep
val h = spawn("h") {
    val k = spawn("k") {
        val m = spawn("m") {
            val x = f.add(1)
            return x
        }
        return f.get()
    }
    return await k
}
val q = await h
if q == 0 { n = 2 }
== right nested three deep after
val h = spawn("h") {
    val k = spawn("k") {
        val m = spawn("m") {
            val x = f.add(1)
            return x
        }
        return f.get()
    }
    return await k
}
val q = await h
if f.get() == 0 { n = 2 }
== right pool no name order
if n == 0 {
    val p = Pool("p", 1)
    spawn("a", p) { f.set(1) }
    spawn("b", p) { f.set(2) }
}
if f.get() == 1 { n = 2 }
== race pool2 no name order
if n == 0 {
    val p = Pool("p", 2)
    spawn("a", p) { f.set(1) }
    spawn("b", p) { f.set(2) }
}
if f.get() == 1 { n = 2 }
'''
ASKS = "    if f.get() == 0 { n = 2 }\n"


def shapes(text):
    for part in re.split(r"(?m)^== ", text)[1:]:
        name, body = part.split("\n", 1)
        yield name, "".join("    " + line + "\n" for line in body.rstrip("\n").split("\n"))


def programs():
    for race, text in ((True, ALIVE), (False, ENDED)):
        for name, body in shapes(text):
            yield name, race, HEAD + HANDLES, body + ASKS
    for name, body in shapes(CREWS):
        race, name = name.split(" ", 1)
        yield name, race == "race", HEAD + POOLS, body


def main():
    ironc = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as folder:
        def wrong(item):
            k, (name, race, head, body) = item
            path = os.path.join(folder, "p%d.iron" % k)
            text = (head + "func run(k: Int) {\n    val f = AtomicInt.new(0)\n    var n = 0\n" + body +
                    "    work(AtomicInt.new(0), W(shared Page()), n)\n}\nfunc main() { run(Int(Time.now_ms() % 3) + 1) }\n")
            with open(path, "w") as f:
                f.write(text)
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if codes == ({"E0379"} if race else set()) and bool(codes) == (p.returncode != 0):
                return None
            return "%s (%s): %s\n%s" % (name, "race" if race else "right", sorted(codes) or p.returncode, body)
        all_of = list(programs())
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            bad = [b for b in pool.map(wrong, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    races = sum(race for _, race, _, _ in all_of)
    print("turn_owner_matrix %s: %d races, %d correct programs, %d wrong" % ("FAILED" if bad else "OK", races, len(all_of) - races, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
