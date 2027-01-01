#!/usr/bin/env python3
"""Late rounds of a long loop, tasks that start late, and the clock of the day, in front
of or in the turns of a parallel `for` (#4223).

Each program is checked with the borrow checker off:

    race       two turns can write the page at once: refused with E0379
    right      no two can: accepted

is_: the programs of the issue. blk_: a `copy` or `drop` block writes in a round that is
not followed one by one. t_: a turn comes to its copy in such a round, also one that asks
an atomic or a lock in each of them. k_: a task before the loop waits for a lock, starts
after `main` went on, or has a handle that moves. c_: two readings of `Time.unix_ms()`,
which may be set back, and of `now_ms`, which may not.

Usage: turn_late_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { %s }
}
'''
WRITES = "self.p.n += 1"
WORK = '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
'''

# (name, do two turns race?): what the block of `W` does, whether WORK is there, and the rest
PROGRAMS = {
    ('blk_boolval', True): ('''for k in range(200000) { val x = k == 190000
            if x { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_boolval', False): ('''for k in range(200000) { val x = k == 200000
            if x { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_break', True): ('''for k in range(200000) { if k == 200000 { break }
            if k == 199999 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_break', False): ('''for k in range(200000) { if k == 1000 { break }
            if k == 199999 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_call', True): ('''for k in range(200000) { if k == 199999 { poke(self.p) } }''', False, False, '''func poke(p: shared Page) { p.n += 1 }
func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_call', False): ('''for k in range(200000) { if k == 200000 { poke(self.p) } }''', False, False, '''func poke(p: shared Page) { p.n += 1 }
func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_drop', True): ('''for k in range(200000) { if k == 199999 { self.p.n += 1 } }''', True, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_drop', False): ('''for k in range(200000) { if k == 200000 { self.p.n += 1 } }''', True, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_else', True): ('''for k in range(200000) { if k < 199999 { } else { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_else', False): ('''for k in range(200000) { if k < 200000 { } else { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_eq', True): ('''for k in range(200000) { if k == 150000 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_eq', False): ('''for k in range(200000) { if k == 200001 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_match', True): ('''for k in range(200000) { match k { 199999 -> { self.p.n += 1 }
                else -> { } } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_match', False): ('''for k in range(200000) { match k { 200000 -> { self.p.n += 1 }
                else -> { } } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_mod', True): ('''for k in range(200000) { if k % 100000 == 99999 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_mod', False): ('''for k in range(200000) { if k % 100000 == 100000 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_nested', True): ('''for j in range(3) { for k in range(100000) { if j == 2 and k == 99999 { self.p.n += 1 } } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_nested', False): ('''for j in range(3) { for k in range(100000) { if j == 3 and k == 99999 { self.p.n += 1 } } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_sub', True): ('''val m = 200000
        for k in range(m) { if k == m - 1 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_sub', False): ('''val m = 200000
        for k in range(m) { if k == m - 0 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_sum', True): ('''var t = 0
        for k in range(200000) { t += k
            if k == 199999 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_sum', False): ('''var t = 0
        for k in range(200000) { t += k
            if k == -1 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_val', True): ('''for k in range(200000) { val x = k * 2
            if x > 399990 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_val', False): ('''for k in range(200000) { val x = k * 2
            if x > 399998 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_while', True): ('''var k = 0
        while k < 200000 { if k == 199999 { self.p.n += 1 }
            k += 1 }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_while', False): ('''var k = 0
        while k < 200000 { if k == 200000 { self.p.n += 1 }
            k += 1 }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_while_sum', True): ('''var k = 0
        var t = 0
        while k <= 200000 { t += k
            if k == 200000 { self.p.n += 1 }
            k += 1 }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('blk_while_sum', False): ('''var k = 0
        var t = 0
        while k <= 200000 { t += k
            if k == 200001 { self.p.n += 1 }
            k += 1 }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('c_mixed', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.now_ms()
    if t > u { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_mixed', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.now_ms()
    if t > u and u > t { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_now', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.now_ms()
    val u = Time.now_ms()
    if t > u { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_now_between', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.now_ms()
    val x = Time.unix_ms()
    val u = Time.now_ms()
    if t > u and x > 5 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t > u { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t > u and u > t { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix_calc', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t - u > 5 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix_calc', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t > u and t - u == 0 and u >= 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix_twice', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if u > t { n += 1 }
    if u > t { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('c_unix_twice', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if u < t and t < u { n += 1 }
    if u > t { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_atomic', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        for k in range(1000) { if g.get() > i and k == 999 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('is_atomic', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        for k in range(1000) { if g.get() > i and k == 1000 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('is_block', True): ('''for k in range(200000) { if k == 199999 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('is_block', False): ('''for k in range(200000) { if k == 200000 { self.p.n += 1 } }''', False, False, '''func work(b: W) {
    for i in range(8) parallel { if i == 3 or i == 4 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    ('is_late', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") { return f.get() }
    f.set(1)
    val q = await h
    if q == 1 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_late', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") { return f.get() }
    f.set(1)
    val q = await h
    if q == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_lock', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1
    }
    if m.lock().get() == 0 { n += 1 }
    if m.lock().get() == 1 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_lock', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1
    }
    if m.lock().get() == 0 { n += 1 }
    if m.lock().get() == 2 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_now', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.now_ms()
    val u = Time.now_ms()
    if t > u { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_take', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_take', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_take_await', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    val q = await k
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_unix', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t > u { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('is_unix', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    if t > u and u > t { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_given', False): (WRITES, False, True, '''func wait(h: [Task[Int]]) -> Int { return 1 }
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    hs.push(h.take())
    val q = wait(hs.take())
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_late', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") { return f.get() }
    f.set(1)
    val q = await h
    if q == 1 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_late', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") { return f.get() }
    f.set(1)
    val q = await h
    if q == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_late_lock', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") { return m.lock().get() }
    m.lock().set(1)
    val q = await h
    if q == 1 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_late_lock', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") { return m.lock().get() }
    m.lock().set(1)
    val q = await h
    if q == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_lock', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1 }
    if m.lock().get() == 0 { n += 1 }
    if m.lock().get() == 1 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_lock', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1 }
    if m.lock().get() == 0 { n += 1 }
    if m.lock().get() == 2 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_lock_await', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1 }
    val q = await h
    if m.lock().get() == 1 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_lock_await', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = Mutex(0)
    val h = spawn("t") {
        m.lock().set(1)
        return 1 }
    val q = await h
    if m.lock().get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    hs.push(h.take())
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    hs.push(h.take())
    if f.get() == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_await', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    hs.push(h.take())
    val q = await hs.pop()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_inner', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    if true {
        val h = spawn("t") {
            f.set(1)
            return 1
        }
        hs.push(h.take())
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_inner', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    if true {
        val h = spawn("t") {
            f.set(1)
            return 1
        }
        hs.push(h.take())
    }
    if f.get() == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_inner_ends', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        val h = spawn("t") {
            f.set(1)
            return 1
        }
        hs.push(h.take())
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_loop', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(2) { val h = spawn("t") {
            f.add(1)
            return 1 }
        hs.push(h.take()) }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_loop', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(2) { val h = spawn("t") {
            f.add(1)
            return 1 }
        hs.push(h.take()) }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_spawn', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_push_spawn', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if f.get() == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_ret', True): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = start(f)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_ret', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = start(f)
    if f.get() == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_rw', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = RWLock(0)
    val h = spawn("t") {
        m.write().set(1)
        return 1 }
    if m.read().get() == 0 { n += 1 }
    if m.read().get() == 1 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_rw', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val m = RWLock(0)
    val h = spawn("t") {
        m.write().set(1)
        return 1 }
    if m.read().get() == 0 { n += 1 }
    if m.read().get() == 2 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_take', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_take', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    if f.get() == 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_take_await', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = h.take()
    val q = await k
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('k_take_inner_ends', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        val h = spawn("t") {
            f.set(1)
            return 1
        }
        val k = h.take()
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('t_atom', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        for k in range(1000) { if g.get() > i and k == 999 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(1) }
        for k in range(1000) { if g.get() > i and k == 999 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_in', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        for k in range(1000) { if g.get() > i { if k == 999 { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_in', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(1) }
        for k in range(1000) { if g.get() > i { if k == 999 { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_rev', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        for k in range(1000) { if k == 999 and g.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_rev', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(1) }
        for k in range(1000) { if k == 999 and g.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_sum', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        var t = 0
        for k in range(1000) { t += g.get()
            if k == 999 { if g.get() > i { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_sum', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(1) }
        var t = 0
        for k in range(1000) { t += g.get()
            if k == 999 { if g.get() > i { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_while', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(2) }
        var k = 0
        while k < 1000 { if g.get() > i and k == 999 { val c = b }
            k += 1 }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_atom_while', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { g.set(1) }
        var k = 0
        while k < 1000 { if g.get() > i and k == 999 { val c = b }
            k += 1 }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_by_i', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == i + 99900 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_by_i', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == i + 100000 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_copy', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == 99999 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_copy', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == 100000 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_lock', True): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i == 7 { m.lock().set(2) }
        for k in range(1000) { if m.lock().get() > i and k == 999 { val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_lock', False): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i == 7 { m.lock().set(2) }
        for k in range(1000) { if m.lock().get() > i and k == 1000 { val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_lock_max', True): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i == 7 { m.lock().set(2) }
        for k in range(1000) { if m.lock().get() > i and k == 999 { val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_lock_max', False): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i == 7 { m.lock().set(1) }
        for k in range(1000) { if m.lock().get() > i and k == 999 { val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_locked', False): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == 99999 { val h = m.lock()
                val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_locked_sum', False): (WRITES, False, False, '''func work(m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        var t = 0
        for k in range(100000) { t += k
            if k == 99999 { val h = m.lock()
                val c = b } }
    }
}
func main() { work(Mutex(0), W(shared Page())) }
'''),
    ('t_one_i', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == 99990 + i and i > 3 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_one_i', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        for k in range(100000) { if k == 99990 + i and i == 3 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_sum', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        var t = 0
        for k in range(100000) { t += k
            if k == 99999 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_sum', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        var t = 0
        for k in range(100000) { t += k
            if k == 100000 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_sum_use', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        var t = 0
        for k in range(100000) { t += 1
            if k == 99999 { if i < 2 { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('t_sum_use', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(8) parallel {
        var t = 0
        for k in range(100000) { t += 1
            if k == 100000 { if i < 2 { val c = b } } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)

    def one(item, folder):
        (name, race), (block, drops, work, rest) = item
        text = HEAD % block + (WORK if work else "") + rest
        if drops:
            text = text.replace("    copy {", "    drop {", 1)
        path = os.path.join(folder, "%s_%s.iron" % (name, "race" if race else "right"))
        with open(path, "w") as f:
            f.write(text)
        p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        if codes == ({"E0379"} if race else set()) and (p.returncode != 0) == race:
            return None
        return "%s, %s: %s\n%s" % (name, "race" if race else "right", " ".join(sorted(codes)) or "accepted", text)

    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        wrong = [w for w in ex.map(lambda item: one(item, folder), PROGRAMS.items()) if w]
    for w in wrong:
        print(w)
    print("turn_late_matrix %s: %d races, %d correct programs, %d wrong"
          % ("FAILED" if wrong else "OK", sum(r for _, r in PROGRAMS), sum(not r for _, r in PROGRAMS), len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
