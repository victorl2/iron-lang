#!/usr/bin/env python3
"""Late rounds of a long loop, tasks that start late, and the clock of the day, in front
of or in the turns of a parallel `for` (#4223).

Each program is checked with the borrow checker off:

    race       two turns can write the page at once: refused with E0379
    right      no two can: accepted

is_: the programs of the issue. blk_: a `copy` or `drop` block writes in a round that is
not followed one by one. t_: a turn comes to its copy in such a round, also one that asks
an atomic or a lock in each of them. k_: a task before the loop waits for a lock, starts
after `main` went on, or has a handle that moves. h_: the handle lies in a
list, and the list or the handle ends, which waits for the task. s_: what a round finds was
set by one before it, or by the caller. c_: two readings of `Time.unix_ms()`,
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
    ('h_round_var_clear', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        var q = j
        val h = spawn("t") {
            f.add(q)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_var_clear', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        var q = j
        val h = spawn("t") {
            f.add(q)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_var_scope', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            var q = j
            val h = spawn("t") {
                f.add(q)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_var_scope', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            var q = j
            val h = spawn("t") {
                f.add(q)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_field_clear', True): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = Cfg(j)
        val h = spawn("t") {
            f.add(q.n)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_field_clear', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = Cfg(j)
        val h = spawn("t") {
            f.add(q.n)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_field_scope', True): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = Cfg(j)
            val h = spawn("t") {
                f.add(q.n)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_field_scope', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = Cfg(j)
            val h = spawn("t") {
                f.add(q.n)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_shared_clear', True): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = shared Cfg(j)
        val h = spawn("t") {
            f.add(q.n)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_shared_clear', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = shared Cfg(j)
        val h = spawn("t") {
            f.add(q.n)
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_shared_scope', True): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = shared Cfg(j)
            val h = spawn("t") {
                f.add(q.n)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_shared_scope', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = shared Cfg(j)
            val h = spawn("t") {
                f.add(q.n)
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_atomic_clear', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = AtomicInt.new(j)
        val h = spawn("t") {
            f.add(q.get())
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_atomic_clear', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) {
        val q = AtomicInt.new(j)
        val h = spawn("t") {
            f.add(q.get())
            return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_atomic_scope', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = AtomicInt.new(j)
            val h = spawn("t") {
                f.add(q.get())
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_atomic_scope', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    if true {
        var hs: [Task[Int]] = []
        for j in range(3) {
            val q = AtomicInt.new(j)
            val h = spawn("t") {
                f.add(q.get())
                return 1 }
            hs.push(h.take()) }
    }
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_bare', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    val on = AtomicInt.new(0)
    var n = 0
    for j in range(3) {
        val q = AtomicInt.new(j)
        spawn("t") {
            f.add(q.get())
            on.add(1)
        } }
    while on.get() < 3 { }
    if f.get() == 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_round_bare', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    val on = AtomicInt.new(0)
    var n = 0
    for j in range(3) {
        val q = AtomicInt.new(j)
        spawn("t") {
            f.add(q.get())
            on.add(1)
        } }
    while on.get() < 3 { }
    if f.get() == 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('s_field', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func sum(o: Cfg) -> Int {
    var t = 0
    var u = 0
    var xs: [Int] = []
    for k in range(50000) { u += 1
        if k > 100 { t = o.n }
        if k == 250000 { xs.push(1) } }
    return t
}
func main() {
    val x = sum(Cfg(2))
    val y = sum(Cfg(0))
    work(AtomicInt.new(0), W(shared Page()), y)
}
'''),
    ('s_field_turn', False): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func sum(o: Cfg) -> Int {
    var t = 0
    var u = 0
    var xs: [Int] = []
    for k in range(50000) { u += 1
        if k > 100 { t = o.n }
        if k == 250000 { xs.push(1) } }
    return t
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        val y = sum(Cfg(i))
        if y != i { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_field_turn', True): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func sum(o: Cfg) -> Int {
    var t = 0
    var u = 0
    var xs: [Int] = []
    for k in range(50000) { u += 1
        if k > 100 { t = o.n }
        if k == 250000 { xs.push(1) } }
    return t
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        val y = sum(Cfg(i))
        if y > 1 { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_idle_grew', False): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func nop() { }
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var o = Cfg(0)
        var t = 0
        for k in range(20000) {
            if k == 5000 or k > 10000 { if t > 5100 { o.n = 1 } }
            elif k == 10000 { nop() }
            elif k == 200000 { val zz = b }
            else { t += 1 }
        }
        if o.n == 0 { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_idle_return', False): (WRITES, False, False, '''func nop() { }
func f() -> Int {
        var t = 0
        for k in range(20000) {
            if k == 5000 or k > 10000 { if t > 5100 { return 0 } }
            elif k == 10000 { nop() }
            elif k == 200000 { nop() }
            else { t += 1 }
        }
        return 1
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        if f() == 1 { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_idle_grew', True): (WRITES, False, False, '''func nop() { }
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var t = 0
        for k in range(20000) {
            if k == 5000 or k > 10000 { if t > 5100 { val c = b } }
            elif k == 10000 { nop() }
            elif k == 200000 { val zz = b }
            else { t += 1 }
        }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_len', True): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var xs: [Int] = []
        for k in range(200000) { if k > 100000 and k < 100003 { xs.push(k) }
            if k == 150000 and xs.len() == 2 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_len', False): (WRITES, False, False, '''func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var xs: [Int] = []
        for k in range(200000) { if k > 100000 and k < 100003 { xs.push(k) }
            if k == 150000 and xs.len() == 0 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_var_argument', True): (WRITES, False, False, '''func setx(var x: Int, v: Int) { x = v }
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var x = 0
        for k in range(200000) { if k == 70 { setx(x, 1) }
            if k == 150000 and x == 1 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_var_argument', False): (WRITES, False, False, '''func setx(var x: Int, v: Int) { x = v }
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var x = 0
        for k in range(200000) { if k == 70 { setx(x, 1) }
            if k == 150000 and x == 0 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_field_set', True): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var o = Cfg(0)
        for k in range(200000) { if k == 150000 { o.n = 1 }
            if k == 150001 and o.n == 1 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_field_set', False): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        var o = Cfg(5)
        for k in range(200000) { if k == 50000 { o.n = 7 }
            if k == 150001 and o.n == 5 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('s_made_in_round', False): (WRITES, False, False, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func work(g: AtomicInt, b: W) {
    for i in range(4) parallel {
        for k in range(200000) { val o = Cfg(k)
            if o.n == 0 - 1 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    ('h_clear', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    hs.clear()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_push_twice2', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(2) { val h = spawn("t") {
        f.set(1)
        return 1 }
        hs.push(h.take()) }
    hs.clear()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_reassign', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    hs = []
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_pop_block', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if true { val p = hs.pop() }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_removeat', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if true { val p = hs.remove(0) }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_two_lists', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if true {
    var gs: [Task[Int]] = []
    gs.push(hs.pop())
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_swap_lists', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    var gs: [Task[Int]] = []
    while hs.len() > 0 { gs.push(hs.pop()) }
    gs.clear()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_swap_lists2', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    if true { var gs: [Task[Int]] = []
    while hs.len() > 0 { gs.push(hs.pop()) } }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_callee_var', False): (WRITES, False, True, '''func fin(var h: [Task[Int]]) { h.clear() }
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    fin(hs)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_callee_var2', False): (WRITES, False, True, '''func fin(var h: [Task[Int]]) { while h.len() > 0 { val q = await h.pop() } }
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    fin(hs)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_callee_var3', False): (WRITES, False, True, '''func fin(var h: [Task[Int]]) { h = [] }
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    fin(hs)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_lock_overwr', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val m = Mutex(0)
    if true {
        val g = m.lock()
        val k = spawn("t") {
            m.lock().set(1)
            return 1 }
        hs.push(k.take())
        g.set(5)
    }
    hs.clear()
    if m.lock().get() == 5 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_push_sum', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) { val h = spawn("t") { return j + f.get() }
        hs.push(h.take()) }
    var s = 0
    while hs.len() > 0 { val z = await hs.pop()
        s += z }
    if s != 3 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_await_drain', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    val h = spawn("t") {
        f.set(1)
        return 1 }
    hs.push(h.take())
    while hs.len() > 0 { val q = await hs.pop() }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_ret_push', True): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    hs.push(start(f))
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_ret', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func start2(f: AtomicInt) -> Task[Int] { return start(f) }
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var k = start(f)
    k = start2(f)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_mv', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var k = start(f)
    val h = start(f)
    k = h.take()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_blk', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var k = start(AtomicInt.new(0))
    if true { k = start(f) }
    await k
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_loop', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var k = start(f)
    for j in range(3) { k = start(f) }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_take', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    hs.push(start(f))
    if true { val gs = hs.take() }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_idx', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    hs.push(start(f))
    hs[0] = start(AtomicInt.new(0))
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_ins', False): (WRITES, False, True, '''func start(f: AtomicInt) -> Task[Int] {
    val h = spawn("t") {
        f.set(1)
        return 1 }
    return h
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    hs.insert(0, start(f))
    hs.clear()
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_cap', False): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) { val q = j + 1
        val h = spawn("t") {
            f.add(q)
            return 1 }
        hs.push(h.take()) }
    for j in range(3) { val z = await hs.pop() }
    if f.get() != 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_obj', False): (WRITES, False, True, '''object Cfg {
    var n: Int
    init(n: Int) { self.n = n }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) { val q = Cfg(j + 1)
        val h = spawn("t") {
            f.add(q.n)
            return 1 }
        hs.push(h.take()) }
    for j in range(3) { val z = await hs.pop() }
    if f.get() != 6 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    ('h_cap', True): (WRITES, False, True, '''func main() {
    val f = AtomicInt.new(0)
    var n = 0
    var hs: [Task[Int]] = []
    for j in range(3) { val q = j + 1
        val h = spawn("t") {
            f.add(q)
            return 1 }
        hs.push(h.take()) }
    if f.get() != 6 { n = 2 }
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
