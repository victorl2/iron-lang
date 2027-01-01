#!/usr/bin/env python3
"""Turns of a parallel `for` that depend on what others change, on late turns and on
what comes before `main` (#4203).

Each program has a loop in which turns copy `b`, whose block writes a page without a
lock, and is checked with the borrow checker off, with each block of BLOCKS, as

    race       two turns can be there at once: refused with E0379
    right      no two can: accepted

atom_, ls_: an atomic or a number in a lock that turns set and ask for. page: a page
that is changed under a lock. late, lt_: a turn after the ones that are followed.
global_, gi_: a global that the declaration of another one changes. lock_number: what
the turns of the first call left. ways, mw_, mi_: more ways to the loop than are
followed. fr_: correct loops for which `main` was not told. wr_: a number that wraps. pv_: a call before the
loop that asks more than is followed, and changes something that the turns ask about. ts_: a task that reads what comes after it. cl_: two
readings of a clock that are held against each other. or_: turns that race only when they are
interrupted more than once, or after turns of an earlier call (numbers of turn_shared_fuzz.py).
nv_: two turns ask for a value that `on` never has, beside something else that races or not.
rd_: the same beside a turn that reads what another one writes. rl_: it does so in a late
round of a loop. np_: beside a parallel loop inside a turn. te_: a task before the loop
that is still running there, or that ended with its handle.

GAPS are correct loops that are refused (#4223). Take a line off with the fix.

Usage: turn_shared_matrix.py IRONC [--jobs N]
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
    %s
}
'''
BLOCKS = {
    "copy": "copy { self.p.n += 1 }",
    "copy long": "copy { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } }",
    "drop": "drop { self.p.n += 1 }",
}

# name: (do two turns race?, what follows HEAD)
PROGRAMS = {
    'atom_issue': (False, '''func work(on: AtomicInt, b: W) {
    if on.get() == 1 { return }
    for i in range(8) parallel {
        if i == 7 { on.set(1) }
        if i < 4 { if on.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'atom_set2': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { on.set(2) }
        if i < 4 { if on.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'atom_set1_gt': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { on.set(1) }
        if i < 4 { if on.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'atom_twovals': (True, '''func work(on: AtomicInt, b: W) {
    if on.get() == 1 { return }
    if on.get() == 2 { return }
    for i in range(8) parallel {
        if i == 7 { on.set(5) }
        if on.get() > i { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'atom_none_sets': (False, '''func work(on: AtomicInt, b: W) {
    if on.get() == 1 { return }
    for i in range(8) parallel {
        if i < 4 { if on.get() > i { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'atom_add': (True, '''func work(on: AtomicInt, b: W) {
    if on.get() == 1 { return }
    for i in range(8) parallel {
        val z = on.add(1)
        if on.get() > i { val c = b }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'late': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i >= 300 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'late_301': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i >= 300 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 300, W(shared Page())) }
'''),
    'late_302': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i >= 300 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 301, W(shared Page())) }
'''),
    'late_known': (True, '''func work(b: W) {
    for i in range(350) parallel { if i >= 300 { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'late_eq': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i == 300 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'late_mod': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i % 300 == 299 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 700, W(shared Page())) }
'''),
    'global_2': (True, '''var G: Int = 0
func work(b: W) { for i in range(4) parallel { if G > i { val c = b } } }
func bump() -> Int {
    G += 2
    return 1
}
val Z: Int = bump()
func main() {
    work(W(shared Page()))
    println("{Z}")
}
'''),
    'global_1': (False, '''var G: Int = 0
func work(b: W) { for i in range(4) parallel { if G > i { val c = b } } }
func bump() -> Int {
    G += 1
    return 1
}
val Z: Int = bump()
func main() {
    work(W(shared Page()))
    println("{Z}")
}
'''),
    'lock_number': (True, '''func work(k: Mutex[Int], b: W) {
    val most = k.lock().get()
    for i in range(8) parallel {
        if i == 0 { k.lock().set(5) }
        if most > i { val c = b }
    }
}
func main() {
    val k = Mutex(1)
    val b = W(shared Page())
    work(k, b)
    work(k, b)
}
'''),
    'lock_number_1': (False, '''func work(k: Mutex[Int], b: W) {
    val most = k.lock().get()
    for i in range(8) parallel {
        if i == 0 { k.lock().set(1) }
        if most > i { val c = b }
    }
}
func main() {
    val k = Mutex(1)
    val b = W(shared Page())
    work(k, b)
    work(k, b)
}
'''),
    'ways': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var n = 0
    if Time.now_ms() % 2 == 1 { n += 1 }
    if Time.now_ms() % 3 == 1 { n += 1 }
    if Time.now_ms() % 4 == 1 { n += 1 }
    if Time.now_ms() % 5 == 1 { n += 1 }
    if Time.now_ms() % 6 == 1 { n += 1 }
    if Time.now_ms() % 7 == 1 { n += 1 }
    if Time.now_ms() % 8 == 1 { n += 1 }
    if Time.now_ms() % 9 == 1 { n += 1 }
    if Time.now_ms() % 10 == 1 { n += 1 }
    if Time.now_ms() % 11 == 1 { n += 1 }
    if Time.now_ms() % 12 == 1 { n += 1 }
    work(n, W(shared Page()))
}
'''),
    'page': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[shared Cup], b: W) {
    for i in range(4) parallel {
        var z = 0
        {
            val g = m.lock()
            val h = g.get()
            h.k += 1
            z = h.k
        }
        if z > 2 { val c = b }
    }
}
func main() { work(Mutex(shared Cup()), W(shared Page())) }
'''),
    'page_not': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[shared Cup], b: W) {
    for i in range(4) parallel {
        var z = 0
        {
            val g = m.lock()
            val h = g.get()
            h.k += 1
            z = h.k
        }
        if z == 3 { val c = b }
    }
}
func main() { work(Mutex(shared Cup()), W(shared Page())) }
'''),
    'fr_two_lists': (False, '''func work(m: [Int], l: [Int], b: W) {
    for i in range(m.len()) parallel {
        if i < l.len() { if m[i] == 1 { if l[i] == 1 { val c = b } } }
    }
}
func main() {
    var m: [Int] = []
    var l: [Int] = []
    for q in range(Time.now_ms() % 40) { m.push(q) }
    for q in range(Time.now_ms() % 40) { l.push(q) }
    work(m, l, W(shared Page()))
}
'''),
    'fr_noise': (False, '''object Cell {
    var k: Int
    init() { self.k = 1 }
}
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val c = shared Cell()
    println("{noise()}")
    work(c.k, W(shared Page()))
}
'''),
    'fr_lockparam': (False, '''func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val k = Mutex(1)
    for i in range(4) parallel { k.lock().set(1) }
    work(k.lock().get(), W(shared Page()))
}
'''),
    'fr_atomparam': (False, '''func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val k = AtomicInt.new(1)
    for i in range(4) parallel { k.set(1) }
    work(k.get(), W(shared Page()))
}
'''),
    'lt_a': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i * 2 > 600 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_b': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i / 100 == 3 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_c': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i == n - 1 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_d': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i >= n - 2 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_e': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i > n { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_h': (True, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i == 299 or i == 300 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'lt_i': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i % 400 == 399 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 700, W(shared Page())) }
'''),
    'lt_j': (True, '''func work(n: Int, b: W) {
    for i in range(n * 2) parallel { if i > 500 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 300, W(shared Page())) }
'''),
    'lt_k': (False, '''func work(n: Int, b: W) {
    for i in range(n) parallel { if i > 5000 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }
'''),
    'gi_two': (True, '''var G: Int = 0
func bump() -> Int {
    G += 1
    return G
}
val Z: Int = bump()
val Y: Int = bump()
func work(b: W) { for i in range(4) parallel { if G > i { val c = b } } }
func main() {
    work(W(shared Page()))
}
'''),
    'gi_copy': (True, '''var G: Int = 0
func bump() -> Int {
    G += 1
    return G
}
val Z: Int = bump() + bump()
val Y: Int = G
func work(b: W) { for i in range(4) parallel { if Y > i { val c = b } } }
func main() {
    work(W(shared Page()))
}
'''),
    'gi_before': (False, '''var G: Int = 0
func bump() -> Int {
    G += 1
    return G
}
val Y: Int = G
val Z: Int = bump() + bump()
func work(b: W) { for i in range(4) parallel { if Y > i { val c = b } } }
func main() {
    work(W(shared Page()))
}
'''),
    'gi_one': (False, '''var G: Int = 0
func bump() -> Int {
    G += 1
    return G
}
val Z: Int = bump()
val Y: Int = Z
func work(b: W) { for i in range(4) parallel { if Y > i { val c = b } } }
func main() {
    work(W(shared Page()))
}
'''),
    'gi_sum': (True, '''var G: Int = 0
func bump() -> Int {
    G += 1
    return G
}
val Z: Int = bump()
val Y: Int = Z + bump()
func work(b: W) { for i in range(4) parallel { if Y > i { val c = b } } }
func main() {
    work(W(shared Page()))
}
'''),
    'ls_claim': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        var mine = false
        {
            val g = m.lock()
            if g.get() == 0 {
                g.set(1)
                mine = true
            }
        }
        if mine { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_claim2': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        var mine = false
        {
            val g = m.lock()
            if g.get() < 2 {
                g.set(g.get() + 1)
                mine = true
            }
        }
        if mine { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_last': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if on.add(1) == 8 { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_deep': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(20) parallel {
        if on.add(1) > 10 { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_deep_not': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(20) parallel {
        if on.add(1) == 11 { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_cas': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if on.compare_and_set(0, 1) { val c = b }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_cas2': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if on.compare_and_set(0, 1) { val c = b }
        if i == 5 { on.set(0) }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_guarded': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 7 { on.set(5) }
        if on.get() > i {
            val g = m.lock()
            val c = b
        }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'ls_two_sets': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 6 { on.set(1) }
        if i == 7 { if on.get() == 1 { on.set(2) } }
        if i < 2 { if on.get() == 2 { val c = b } }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'mw_own': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 3 }
    if Time.now_ms() % 3 == 1 { n = 0 + n }
    if Time.now_ms() % 4 == 1 { n = 0 + n }
    if Time.now_ms() % 5 == 1 { n = 0 + n }
    if Time.now_ms() % 6 == 1 { n = 0 + n }
    if Time.now_ms() % 7 == 1 { n = 0 + n }
    if Time.now_ms() % 8 == 1 { n = 0 + n }
    if Time.now_ms() % 9 == 1 { n = 0 + n }
    if Time.now_ms() % 10 == 1 { n = 0 + n }
    if Time.now_ms() % 11 == 1 { n = 0 + n }
    if Time.now_ms() % 12 == 1 { n = 0 + n }
    if Time.now_ms() % 13 == 1 { n = 0 + n }
    work(n, W(shared Page()))
}
'''),
    'mw_last_all': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n += 1 }
    if Time.now_ms() % 4 == 1 { n += 1 }
    if Time.now_ms() % 5 == 1 { n += 1 }
    if Time.now_ms() % 6 == 1 { n += 1 }
    if Time.now_ms() % 7 == 1 { n += 1 }
    if Time.now_ms() % 8 == 1 { n += 1 }
    if Time.now_ms() % 9 == 1 { n += 1 }
    if Time.now_ms() % 10 == 1 { n += 1 }
    if Time.now_ms() % 11 == 1 { n += 1 }
    if Time.now_ms() % 12 == 1 { n += 1 }
    if Time.now_ms() % 13 == 1 { n += 1 }
    work(n, W(shared Page()))
}
'''),
    'mi_a': (True, '''func work(b: W) {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 3 }
    if Time.now_ms() % 3 == 1 { n = n }
    if Time.now_ms() % 4 == 1 { n = n }
    if Time.now_ms() % 5 == 1 { n = n }
    if Time.now_ms() % 6 == 1 { n = n }
    if Time.now_ms() % 7 == 1 { n = n }
    if Time.now_ms() % 8 == 1 { n = n }
    if Time.now_ms() % 9 == 1 { n = n }
    if Time.now_ms() % 10 == 1 { n = n }
    if Time.now_ms() % 11 == 1 { n = n }
    if Time.now_ms() % 12 == 1 { n = n }
    if Time.now_ms() % 13 == 1 { n = n }
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'mi_b': (False, '''func work(b: W) {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n = n }
    if Time.now_ms() % 4 == 1 { n = n }
    if Time.now_ms() % 5 == 1 { n = n }
    if Time.now_ms() % 6 == 1 { n = n }
    if Time.now_ms() % 7 == 1 { n = n }
    if Time.now_ms() % 8 == 1 { n = n }
    if Time.now_ms() % 9 == 1 { n = n }
    if Time.now_ms() % 10 == 1 { n = n }
    if Time.now_ms() % 11 == 1 { n = n }
    if Time.now_ms() % 12 == 1 { n = n }
    if Time.now_ms() % 13 == 1 { n = n }
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'mi_none': (False, '''func work(b: W) {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 0 }
    if Time.now_ms() % 3 == 1 { n = 0 }
    if Time.now_ms() % 4 == 1 { n = 0 }
    if Time.now_ms() % 5 == 1 { n = 0 }
    if Time.now_ms() % 6 == 1 { n = 0 }
    if Time.now_ms() % 7 == 1 { n = 0 }
    if Time.now_ms() % 8 == 1 { n = 0 }
    if Time.now_ms() % 9 == 1 { n = 0 }
    if Time.now_ms() % 10 == 1 { n = 0 }
    if Time.now_ms() % 11 == 1 { n = 0 }
    if Time.now_ms() % 12 == 1 { n = 0 }
    if Time.now_ms() % 13 == 1 { n = 0 }
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'mi_sum': (True, '''func work(b: W) {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n += 1 }
    if Time.now_ms() % 4 == 1 { n += 1 }
    if Time.now_ms() % 5 == 1 { n += 1 }
    if Time.now_ms() % 6 == 1 { n += 1 }
    if Time.now_ms() % 7 == 1 { n += 1 }
    if Time.now_ms() % 8 == 1 { n += 1 }
    if Time.now_ms() % 9 == 1 { n += 1 }
    if Time.now_ms() % 10 == 1 { n += 1 }
    if Time.now_ms() % 11 == 1 { n += 1 }
    if Time.now_ms() % 12 == 1 { n += 1 }
    if Time.now_ms() % 13 == 1 { n += 1 }
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'mi_late': (True, '''func work(b: W) {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n = n + 1 }
    if Time.now_ms() % 4 == 1 { n = n + 1 }
    if Time.now_ms() % 5 == 1 { n = n + 1 }
    if Time.now_ms() % 6 == 1 { n = n + 1 }
    if Time.now_ms() % 7 == 1 { n = n + 1 }
    if Time.now_ms() % 8 == 1 { n = n + 1 }
    if Time.now_ms() % 9 == 1 { n = n + 1 }
    if Time.now_ms() % 10 == 1 { n = n + 1 }
    if Time.now_ms() % 11 == 1 { n = n + 1 }
    if Time.now_ms() % 12 == 1 { n = n + 1 }
    if Time.now_ms() % 13 == 1 { n = n + 1 }
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'wr_a': (True, '''func work(n: Int, b: W) {
    var most = n
    most += 1
    for i in range(4) parallel { if most < 0 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 9223372036854775806, W(shared Page())) }
'''),
    'wr_b': (False, '''func work(n: Int, b: W) {
    var most = n
    most += 1
    for i in range(4) parallel { if most < 0 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 5, W(shared Page())) }
'''),
    'ways_not': (False, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n = 1 }
    if Time.now_ms() % 4 == 1 { n = 1 }
    if Time.now_ms() % 5 == 1 { n = 1 }
    if Time.now_ms() % 6 == 1 { n = 1 }
    if Time.now_ms() % 7 == 1 { n = 1 }
    if Time.now_ms() % 8 == 1 { n = 1 }
    if Time.now_ms() % 9 == 1 { n = 1 }
    if Time.now_ms() % 10 == 1 { n = 1 }
    if Time.now_ms() % 11 == 1 { n = 1 }
    if Time.now_ms() % 12 == 1 { n = 1 }
    work(n, W(shared Page()))
}
'''),
    'ls_two_sets_not': (False, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
func work(m: Mutex[Int], on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 6 { on.set(1) }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i < 2 { if on.get() == 2 { val c = b } }
    }
}
func main() { work(Mutex(0), AtomicInt.new(0), W(shared Page())) }
'''),
    'mw_own_not': (False, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var n = 0
    if Time.now_ms() % 2 == 1 { n = 1 }
    if Time.now_ms() % 3 == 1 { n = 0 + n }
    if Time.now_ms() % 4 == 1 { n = 0 + n }
    if Time.now_ms() % 5 == 1 { n = 0 + n }
    if Time.now_ms() % 6 == 1 { n = 0 + n }
    if Time.now_ms() % 7 == 1 { n = 0 + n }
    if Time.now_ms() % 8 == 1 { n = 0 + n }
    if Time.now_ms() % 9 == 1 { n = 0 + n }
    if Time.now_ms() % 10 == 1 { n = 0 + n }
    if Time.now_ms() % 11 == 1 { n = 0 + n }
    if Time.now_ms() % 12 == 1 { n = 0 + n }
    if Time.now_ms() % 13 == 1 { n = 0 + n }
    work(n, W(shared Page()))
}
'''),
    'wr_c': (False, '''func work(n: Int, b: W) {
    var most = n
    most += 1
    for i in range(4) parallel { if most < 0 { val c = b } }
}
func main() { work(Time.now_ms() % 2 + 9223372036854775805, W(shared Page())) }
'''),
    'pv_global': (True, '''var G: Int = 0
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    G = 5
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(G, W(shared Page()))
    println("{z}")
}
'''),
    'pv_global_not': (False, '''var G: Int = 0
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    G = 1
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(G, W(shared Page()))
    println("{z}")
}
'''),
    'pv_lock': (True, '''val L = Mutex(0)
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    L.lock().set(5)
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(L.lock().get(), W(shared Page()))
    println("{z}")
}
'''),
    'pv_atomic': (True, '''val A = AtomicInt.new(0)
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    A.set(5)
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(A.get(), W(shared Page()))
    println("{z}")
}
'''),
    'pv_list': (True, '''var X: [Int] = [0]
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    X[0] = 5
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(X[0], W(shared Page()))
    println("{z}")
}
'''),
    'pv_page': (True, '''object Cup {
    var k: Int
    init() { self.k = 0 }
}
val P: shared Cup = shared Cup()
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    P.k = 5
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(P.k, W(shared Page()))
    println("{z}")
}
'''),
    'pv_result': (True, '''
func noise() -> Int {
    var s = 0
    if Time.now_ms() % 2 == 1 { s += 0 }
    if Time.now_ms() % 3 == 1 { s += 1 }
    if Time.now_ms() % 4 == 1 { s += 2 }
    if Time.now_ms() % 5 == 1 { s += 3 }
    if Time.now_ms() % 6 == 1 { s += 4 }
    if Time.now_ms() % 7 == 1 { s += 5 }
    if Time.now_ms() % 8 == 1 { s += 6 }
    if Time.now_ms() % 9 == 1 { s += 7 }
    if Time.now_ms() % 10 == 1 { s += 8 }
    if Time.now_ms() % 11 == 1 { s += 9 }
    if Time.now_ms() % 12 == 1 { s += 10 }
    if Time.now_ms() % 13 == 1 { s += 11 }
    return s
}
func work(n: Int, b: W) {
    for i in range(8) parallel { if n > i { val c = b } }
}
func main() {
    val z = noise()
    work(z, W(shared Page()))
    println("{z}")
}
'''),
    'ts_main_sets': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    val on = AtomicInt.new(0)
    val h = spawn("t") { return on.get() }
    on.set(5)
    val n = await h
    work(n, W(shared Page()))
}
'''),
    'ts_main_sets_1': (False, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    val on = AtomicInt.new(0)
    val h = spawn("t") { return on.get() }
    on.set(1)
    val n = await h
    work(n, W(shared Page()))
}
'''),
    'ts_lock': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    val m = Mutex(0)
    val h = spawn("t") { return m.lock().get() }
    m.lock().set(5)
    val n = await h
    work(n, W(shared Page()))
}
'''),
    'ts_loop': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    val m = AtomicInt.new(0)
    val o = Mutex(0)
    val h = spawn("t") { for i in range(2) parallel { if m.get() > 0 { o.lock().set(5) } } }
    m.set(1)
    await h
    work(o.lock().get(), W(shared Page()))
}
'''),
    'ts_turn': (True, '''func work(n: Int, b: W) {
    for i in range(4) parallel { if n > i { val c = b } }
}
func main() {
    var X: [Int] = [0, 0]
    for i in range(2) parallel {
        val m = AtomicInt.new(0)
        val h = spawn("t") { return m.get() }
        m.set(5)
        X[i] = await h
    }
    work(X[0], W(shared Page()))
}
'''),
    'cl_issue': (True, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    if u > t { n += 1 }
    if u > t { n += 1 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_set_back': (False, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.unix_ms()
    val u = Time.unix_ms()
    var n = 0
    if t > u { n += 1 }
    if t > u { n += 1 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_back': (False, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    if t > u { n += 1 }
    if t > u { n += 1 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_other_clock': (False, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ns()
    val u = Time.now_ms()
    var n = 0
    if t > u { n += 2 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_difference': (True, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    if u - t > 3 { n += 2 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_less': (False, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    if u - t < 0 { n += 2 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_three': (True, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    val v = Time.now_ms()
    if u > t { n += 1 }
    if v > u { n += 1 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_circle': (False, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    val v = Time.now_ms()
    if u > t { n += 1 }
    if t > v { n += 1 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_same': (True, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    if u == t { n += 2 }
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'cl_rest': (True, '''func work(n: Int, on: AtomicInt, b: W) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val t = Time.now_ms()
    val u = Time.now_ms()
    var n = 0
    n = (u - t) % 3
    work(n, AtomicInt.new(0), W(shared Page()))
}
'''),
    'lt_issue': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(400) parallel {
        if i == 300 {
            on.set(7)
            { val c = b }
        }
        if i == 301 { if on.get() == 7 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'lt_rest_of_seven': (True, '''func work(b: W) {
    for i in range(400) parallel {
        if i * 7 % 1000 > 990 { val c = b }
    }
}
func main() { work(W(shared Page())) }
'''),
    'lt_two_squares': (True, '''func work(b: W) {
    for i in range(400) parallel {
        if i * i == 99856 or i * i == 100489 { val c = b }
    }
}
func main() { work(W(shared Page())) }
'''),
    'lt_last_square': (False, '''func work(b: W) {
    for i in range(400) parallel {
        if i * i > 158500 { val c = b }
    }
}
func main() { work(W(shared Page())) }
'''),
    'nv_issue': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i == 6 { on.set(1) }
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'nv_control': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_setter': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 6 { on.set(1) }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_real': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 6 { on.set(2) }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_real_elsewhere': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 or i == 4 { val c = b }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_after_flag': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            { val c = b }
            on.set(1)
        }
        if i == 4 { if on.get() == 1 { val c = b } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_after_flag_early': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            on.set(1)
            val c = b
        }
        if i == 4 { if on.get() == 1 { val c = b } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_read_field': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
        if i == 4 { println("{b.p.n}") }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_read_field_call': (True, '''func look(b: W) -> Int { return b.p.n }
func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
        if i == 4 { if look(b) == 7 { println("x") } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_read_decides': (True, '''func look(b: W) -> Int { return b.p.n }
func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
        if i == 4 { if look(b) == 1 { on.set(1) } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_task_in_turn': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val h = spawn("t") {
                val c = b
                return 1
            }
            val d = b
            val z = await h
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_task_outside': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
    }
}
func main() {
    val on = AtomicInt.new(0)
    val b = W(shared Page())
    val h = spawn("t") {
        val c = b
        return 1
    }
    work(on, b)
    val z = await h
}
'''),
    'nv_work_in_task': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
    }
}
func main() {
    val on = AtomicInt.new(0)
    val b = W(shared Page())
    val h = spawn("t") {
        work(on, b)
        return 1
    }
    work(on, b)
    val z = await h
}
'''),
    'nv_two_locks': (True, '''func work(on: AtomicInt, b: W, m: Mutex[Int], k: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = b
        }
        if i == 4 {
            val g = k.lock()
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), Mutex(0), Mutex(0))
}
'''),
    'nv_one_lock': (False, '''func work(on: AtomicInt, b: W, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 or i == 4 {
            val g = m.lock()
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), Mutex(0))
}
'''),
    'nv_rw_read': (True, '''func work(on: AtomicInt, b: W, m: RWLock[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 or i == 4 {
            val g = m.read()
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), RWLock(0))
}
'''),
    'nv_rw_write': (False, '''func work(on: AtomicInt, b: W, m: RWLock[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 or i == 4 {
            val g = m.write()
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), RWLock(0))
}
'''),
    'nv_two_names': (True, '''func work(on: AtomicInt, b: W, d: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
        if i == 4 { val c = d }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), W(p))
}
'''),
    'nv_two_names_apart': (False, '''func work(on: AtomicInt, b: W, d: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = b }
        if i == 4 { val c = d }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), W(shared Page()))
}
'''),
    'nv_channel': (True, '''func work(on: AtomicInt, b: W, ch: Channel[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            ch.send(1)
            val c = b
        }
        if i == 4 {
            val x = ch.recv()
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), Channel[Int](4))
}
'''),
    'nv_global_read': (True, '''var G: Int = 0
object V {
    val k: Int
    init() { self.k = 0 }
    copy { G += 1 }
}
func look() -> Int { return G }
func work(on: AtomicInt, b: W, v: V) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = v }
        if i == 4 { if look() == 9 { println("y") } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), V())
}
'''),
    'nv_list_elem': (True, '''func work(on: AtomicInt, b: W, bs: [W], k: Int) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { val c = bs[k] }
        if i == 4 { val c = bs[0] }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()), [W(shared Page()), W(shared Page())], Time.now_ms() % 2)
}
'''),
    'nv_many_turns': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(40) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 30 or i == 31 { val c = b }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_many_setters': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        val z = on.add(4)
        if i == 3 and z == 24 { val c = b }
        if i == 4 and z > 20 { val c = b }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_spin': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            { val c = b }
            on.set(1)
        }
        if i == 4 {
            while on.get() != 1 { }
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_spin_bad': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            on.set(1)
            val c = b
        }
        if i == 4 {
            while on.get() != 1 { }
            val c = b
        }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_clock_turn': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { if Time.now_ms() % 2 == 0 { val c = b } }
        if i == 4 { if Time.now_ms() % 2 == 1 { val c = b } }
    }
}
func main() {
    work(AtomicInt.new(0), W(shared Page()))
}
'''),
    'nv_fn_value': (True, '''func work(on: AtomicInt, b: W, f: func() -> Void) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 { f() }
        if i == 4 { val c = b }
    }
}
func main() {
    val b = W(shared Page())
    val p = b.p
    work(AtomicInt.new(0), b, func() -> Void { p.n += 1 })
}
'''),
    'or_two_turns': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(2) parallel {
        val v1 = on.add(1)
        if v1 == 1 {
            { val c2 = b }
            { val c3 = b }
        }
        {
            val g4 = m.lock()
            val v5 = g4.get()
            g4.set(g4.get() + 1)
            if v5 >= i {
                g4.set(g4.get() + 1)
            }
        }
        if i < 2 {
            var v8 = 0
            {
                val g7 = m.lock()
                v8 = g7.get()
            }
            if v8 > 2 {
                var v10 = 0
                {
                    val g9 = m.lock()
                    v10 = g9.get()
                    g9.set(g9.get() + 1)
                }
                if v10 > 1 {
                    {
                        val g11 = m.lock()
                        val v12 = g11.get()
                        if v12 != 1 {
                            { val c13 = b }
                            { val c14 = b }
                        }
                    }
                    { val c15 = b }
                }
                if on.compare_and_set(1, 0) {
                    var v17 = 0
                    {
                        val g16 = m.lock()
                        v17 = g16.get()
                    }
                    if v17 != 1 {
                        { val c18 = b }
                        { val c19 = b }
                    }
                    {
                        val g20 = m.lock()
                        val v21 = g20.get()
                        if v21 < 2 {
                            { val c22 = b }
                        }
                    }
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(3)
    val m = Mutex(Time.now_ms() % 3)
    val b = W(shared Page())
    work(on, m, b)
}
'''),
    'or_in_turns': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i == 4 {
            val v1 = on.swap(1)
            if v1 >= i {
                {
                    val g2 = m.lock()
                    val v3 = g2.get()
                    g2.set(g2.get() + 1)
                    if v3 == 1 {
                        g2.set(2)
                        { val c5 = b }
                    }
                }
                var v7 = 0
                {
                    val g6 = m.lock()
                    v7 = g6.get()
                    g6.set(g6.get() + 1)
                }
                if v7 != 1 {
                    { val c8 = b }
                }
            }
            on.set(3)
        }
        if i < 2 {
            var v10 = 0
            {
                val g9 = m.lock()
                v10 = g9.get()
            }
            if v10 != 2 {
                var v12 = 0
                {
                    val g11 = m.lock()
                    v12 = g11.get()
                }
                if v12 == 1 {
                    var v14 = 0
                    {
                        val g13 = m.lock()
                        v14 = g13.get()
                        g13.set(1)
                    }
                    if v14 < 1 {
                        { val c15 = b }
                    }
                    {
                        val g16 = m.lock()
                        val v17 = g16.get()
                        g16.set(1)
                        if v17 > i {
                            { val c18 = b }
                        }
                    }
                }
                var v20 = 0
                {
                    val g19 = m.lock()
                    v20 = g19.get()
                    g19.set(g19.get() + 1)
                }
                if v20 < 0 {
                    var v22 = 0
                    {
                        val g21 = m.lock()
                        v22 = g21.get()
                    }
                    if v22 >= 2 {
                        { val c23 = b }
                        { val c24 = b }
                    }
                    { val c25 = b }
                }
            }
            var v27 = 0
            {
                val g26 = m.lock()
                v27 = g26.get()
                g26.set(3)
            }
            if v27 < 3 {
                { val c28 = b }
            }
        }
        if i >= 6 {
            on.set(3)
        }
    }
}
func main() {
    val on = AtomicInt.new(0)
    val m = Mutex(0)
    val b = W(shared Page())
    work(on, m, b)
}
'''),
    'or_three_deep': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i >= 6 {
            val v1 = on.add(1)
            if v1 != 2 {
                var v3 = 0
                {
                    val g2 = m.lock()
                    v3 = g2.get()
                }
                if v3 != 1 {
                    var v5 = 0
                    {
                        val g4 = m.lock()
                        v5 = g4.get()
                    }
                    if v5 == 2 {
                        { val c6 = b }
                    }
                    var v8 = 0
                    {
                        val g7 = m.lock()
                        v8 = g7.get()
                        g7.set(g7.get() + 1)
                    }
                    if v8 != 1 {
                        { val c9 = b }
                        { val c10 = b }
                    }
                }
            }
        }
        if i == 5 {
            val v11 = on.swap(3)
            if v11 != i {
                {
                    val g12 = m.lock()
                    val v13 = g12.get()
                    if v13 > 1 {
                        g12.set(1)
                        { val c15 = b }
                    }
                }
                if on.compare_and_set(2, 2) {
                    { val c16 = b }
                    var v18 = 0
                    {
                        val g17 = m.lock()
                        v18 = g17.get()
                        g17.set(2)
                    }
                    if v18 == i {
                        { val c19 = b }
                    }
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(3)
    val m = Mutex(0)
    val b = W(shared Page())
    work(on, m, b)
    work(on, m, b)
}
'''),
    'or_back_and_forth': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(4) parallel {
        if i < 2 {
            var v2 = 0
            {
                val g1 = m.lock()
                v2 = g1.get()
                g1.set(3)
            }
            if v2 >= 1 {
                var v4 = 0
                {
                    val g3 = m.lock()
                    v4 = g3.get()
                    g3.set(g3.get() + 1)
                }
                if v4 != 3 {
                    { val c5 = b }
                }
            }
        }
        if i == 3 {
            val v6 = on.get()
            if v6 >= 3 {
                { val c7 = b }
            }
        }
        if i == 0 {
            {
                val g8 = m.lock()
                val v9 = g8.get()
                g8.set(g8.get() + 1)
                if v9 > 1 {
                    { val c10 = b }
                    g8.set(0)
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(Time.now_ms() % 3)
    val m = Mutex(1)
    val b = W(shared Page())
    work(on, m, b)
}
'''),
    'or_second_call': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(4) parallel {
        if i == 3 {
            val v1 = on.get()
            if v1 < 3 {
                var v3 = 0
                {
                    val g2 = m.lock()
                    v3 = g2.get()
                    g2.set(1)
                }
                if v3 < 1 {
                    { val c4 = b }
                    { val c5 = b }
                }
                { val c6 = b }
            }
            {
                val g7 = m.lock()
                val v8 = g7.get()
                if v8 == 1 {
                    g7.set(g7.get() + 1)
                }
            }
        }
        if i == 0 {
            var v11 = 0
            {
                val g10 = m.lock()
                v11 = g10.get()
            }
            if v11 > 1 {
                { val c12 = b }
                {
                    val g13 = m.lock()
                    val v14 = g13.get()
                    g13.set(2)
                    if v14 > 2 {
                        { val c15 = b }
                        { val c16 = b }
                    }
                }
            }
            on.set(0)
        }
    }
}
func main() {
    val on = AtomicInt.new(3)
    val m = Mutex(Time.now_ms() % 3)
    val b = W(shared Page())
    work(on, m, b)
    work(on, m, b)
}
'''),
    'or_two_rests': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(2) parallel {
        if i == 1 {
            val v1 = on.get()
            if v1 == 1 {
                { val c2 = b }
                { val c3 = b }
            }
        }
        if i < 2 {
            if on.compare_and_set(1, 1) {
                {
                    val g4 = m.lock()
                    val v5 = g4.get()
                    if v5 < i {
                        { val c6 = b }
                        { val c7 = b }
                    }
                }
                var v9 = 0
                {
                    val g8 = m.lock()
                    v9 = g8.get()
                }
                if v9 >= 2 {
                    { val c10 = b }
                    if on.compare_and_set(2, 2) {
                        { val c11 = b }
                        { val c12 = b }
                    }
                }
            }
            var v14 = 0
            {
                val g13 = m.lock()
                v14 = g13.get()
                g13.set(g13.get() + 1)
            }
            if v14 == 1 {
                var v16 = 0
                {
                    val g15 = m.lock()
                    v16 = g15.get()
                }
                if v16 > 3 {
                    { val c17 = b }
                }
                {
                    val g18 = m.lock()
                    val v19 = g18.get()
                    if v19 < 1 {
                        { val c20 = b }
                    }
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(Time.now_ms() % 3)
    val m = Mutex(Time.now_ms() % 3)
    val b = W(shared Page())
    work(on, m, b)
}
'''),
    'or_two_calls': (True, '''func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(8) parallel {
        if i < 2 {
            {
                val g1 = m.lock()
                val v2 = g1.get()
                if v2 > 3 {
                    { val c3 = b }
                }
            }
            val v4 = on.swap(1)
            if v4 > 1 {
                { val c5 = b }
                { val c6 = b }
            }
        }
        if i == 5 {
            val v7 = on.get()
            if v7 > 1 {
                var v9 = 0
                {
                    val g8 = m.lock()
                    v9 = g8.get()
                    g8.set(2)
                }
                if v9 > 3 {
                    {
                        val g10 = m.lock()
                        val v11 = g10.get()
                        if v11 == 2 {
                            { val c12 = b }
                            { val c13 = b }
                        }
                    }
                }
            }
            val v14 = on.get()
            if v14 == 2 {
                var v16 = 0
                {
                    val g15 = m.lock()
                    v16 = g15.get()
                    g15.set(1)
                }
                if v16 != 3 {
                    var v18 = 0
                    {
                        val g17 = m.lock()
                        v18 = g17.get()
                        g17.set(g17.get() + 1)
                    }
                    if v18 < 0 {
                        { val c19 = b }
                    }
                    { val c20 = b }
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(Time.now_ms() % 3)
    val m = Mutex(Time.now_ms() % 3)
    val b = W(shared Page())
    work(on, m, b)
    work(on, m, b)
}
'''),
    'gi_no_copy': (False, '''var G = 0
object K {
    val p: Int
    init(p: Int) { self.p = p }
    copy { G += 5 }
}
val Y = K(1)
func work(b: W) {
    for i in range(4) parallel { if G > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'gi_val_copies': (True, '''var G = 0
object K {
    val p: Int
    init(p: Int) { self.p = p }
    copy { G += 5 }
}
val Y = K(1)
val Z = Y
func work(b: W) {
    for i in range(4) parallel { if G > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'gi_list_copies': (True, '''var G = 0
object K {
    val p: Int
    init(p: Int) { self.p = p }
    copy { G += 5 }
}
val Y = K(1)
val Z = [Y, Y]
func work(b: W) {
    for i in range(4) parallel { if G > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'gi_copy_call': (True, '''var G = 0
object K {
    val p: Int
    init(p: Int) { self.p = p }
    copy { G += 5 }
}
val Y = K(1)
val Z = Y.copy()
func work(b: W) {
    for i in range(4) parallel { if G > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'gi_element_copies': (True, '''var G = 0
object K {
    val p: Int
    init(p: Int) { self.p = p }
    copy { G += 5 }
}
val Y = [K(1)]
val Z = Y[0]
func work(b: W) {
    for i in range(4) parallel { if G > i { val c = b } }
}
func main() { work(W(shared Page())) }
'''),
    'ts_between_two_reads': (True, '''func work(f: AtomicBool, b: W) {
    if f.get() { return }
    val now = f.get()
    for i in range(4) parallel { if now { val c = b } }
}
func main() {
    val f = AtomicBool.new(false)
    val h = spawn("t") {
        f.set(true)
        return 1
    }
    work(f, W(shared Page()))
    val z = await h
}
'''),
    'ts_between_two_numbers': (True, '''func work(f: AtomicInt, b: W) {
    if f.get() == 1 { return }
    val now = f.get() == 1
    for i in range(4) parallel { if now { val c = b } }
}
func main() {
    val f = AtomicInt.new(0)
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    work(f, W(shared Page()))
    val z = await h
}
'''),
    'ts_between_not': (False, '''func work(f: AtomicBool, b: W) {
    if not f.get() { return }
    val now = f.get()
    for i in range(4) parallel { if not now { val c = b } }
}
func main() {
    val f = AtomicBool.new(false)
    val h = spawn("t") {
        f.set(true)
        return 1
    }
    work(f, W(shared Page()))
    val z = await h
}
'''),
    'ts_no_task': (False, '''func work(f: AtomicBool, b: W) {
    if f.get() { return }
    val now = f.get()
    for i in range(4) parallel { if now { val c = b } }
}
func main() {
    val f = AtomicBool.new(false)
    val h = 0
    work(f, W(shared Page()))
}
'''),
    'np_order': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 5 {
            for j in range(2) parallel {
                if j == 0 { if on.get() == 1 { on.set(2) } }
                if j == 1 { on.set(1) }
            }
        }
        if i == 3 or i == 4 { if on.get() == 2 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'np_order_call': (True, '''func inner(on: AtomicInt) {
    for j in range(2) parallel {
        if j == 0 { if on.get() == 1 { on.set(2) } }
        if j == 1 { on.set(1) }
    }
}
func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 5 { inner(on) }
        if i == 3 or i == 4 { if on.get() == 2 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'np_in_line_not': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 5 {
            if on.get() == 1 { on.set(2) }
            on.set(1)
        }
        if i == 3 or i == 4 { if on.get() == 2 { val c = b } }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'rl_for': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 3 { val c = b }
        if i == 4 {
            var t = 0
            for k in range(1000) { if k == 999 { t = b.p.n } }
            println("{t}")
        }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'rl_while': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 3 { val c = b }
        if i == 4 {
            var t = 0
            var k = 0
            while k < 1000 {
                if k == 999 { t = b.p.n }
                k += 1
            }
            println("{t}")
        }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'rl_list': (True, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 3 { val c = b }
        if i == 4 {
            var l: [Int] = []
            for k in range(1000) { l.push(k) }
            var t = 0
            for x in l { if x == 999 { t = b.p.n } }
            println("{t}")
        }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'rl_none_not': (False, '''func work(on: AtomicInt, b: W) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 50 { val c = b } }
        if i == 7 { if on.get() == 51 { on.set(50) } }
        if i == 3 { val c = b }
        if i == 4 {
            var t = 0
            for k in range(1000) { if k == 999 { t = k } }
            println("{t}")
        }
    }
}
func main() { work(AtomicInt.new(0), W(shared Page())) }
'''),
    'te_two_not': (False, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    {
        val h = spawn("t") {
            f.set(1)
            return 1
        }
        val k = spawn("u") {
            f.set(2)
            f.set(3)
            return 1
        }
    }
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_two_call_not': (False, '''func start(f: AtomicInt) {
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    val k = spawn("u") {
        f.set(2)
        f.set(3)
        return 1
    }
}
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    start(f)
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'rd_first': (True, '''func work(on: AtomicInt, b: W, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            println("{b.p.n}")
        }
        if i == 4 {
            val c = b
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Mutex(0))
}
'''),
    'rd_last': (True, '''func work(on: AtomicInt, b: W, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = b
        }
        if i == 4 {
            println("{b.p.n}")
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Mutex(0))
}
'''),
    'rd_in_copy': (True, '''object R {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { println("{self.p.n}") }
}
func work(on: AtomicInt, b: W, r: R, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = b
        }
        if i == 4 {
            val c = r
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), R(p), Mutex(0))
}
'''),
    'rd_in_drop': (True, '''object R {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    drop { println("{self.p.n}") }
}
func work(on: AtomicInt, b: W, r: R, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = b
        }
        if i == 4 {
            val c = r
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), R(p), Mutex(0))
}
'''),
    'rd_whole': (True, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = o
        }
        if i == 4 {
            val z = o.p.q
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'rd_whole_kept': (True, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = o
        }
        if i == 4 {
            val z = [o.p.q]
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'rd_part': (True, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val c = o
        }
        if i == 4 {
            val z = o.p.q.x
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'rd_first_not': (False, '''func work(on: AtomicInt, b: W, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            println("{b.p.n}")
        }
        if i == 4 {
            val g = m.lock()
            val c = b
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Mutex(0))
}
'''),
    'rd_last_not': (False, '''func work(on: AtomicInt, b: W, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = b
        }
        if i == 4 {
            val g = m.lock()
            println("{b.p.n}")
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Mutex(0))
}
'''),
    'rd_in_copy_not': (False, '''object R {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { println("{self.p.n}") }
}
func work(on: AtomicInt, b: W, r: R, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = b
        }
        if i == 4 {
            val g = m.lock()
            val c = r
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), R(p), Mutex(0))
}
'''),
    'rd_in_drop_not': (False, '''object R {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    drop { println("{self.p.n}") }
}
func work(on: AtomicInt, b: W, r: R, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = b
        }
        if i == 4 {
            val g = m.lock()
            val c = r
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), R(p), Mutex(0))
}
'''),
    'rd_whole_not': (False, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = o
        }
        if i == 4 {
            val g = m.lock()
            val z = o.p.q
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'rd_whole_kept_not': (False, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = o
        }
        if i == 4 {
            val g = m.lock()
            val z = [o.p.q]
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'rd_part_not': (False, '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var q: Q
    init() { self.q = Q() }
}
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = o
        }
        if i == 4 {
            val g = m.lock()
            val z = o.p.q.x
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0))
}
'''),
    'te_left': (True, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_bare': (True, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    spawn("t") { f.set(1) }
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_between': (True, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    var n = 0
    if f.get() == 0 { n += 1 }
    if f.get() == 1 { n += 1 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_block_not': (False, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    {
        val h = spawn("t") {
            f.set(1)
            return 1
        }
    }
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_block_bare': (True, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    {
        spawn("t") { f.set(1) }
    }
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_call_not': (False, '''func start(f: AtomicInt) {
    val h = spawn("t") {
        f.set(1)
        return 1
    }
}
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    start(f)
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_early_not': (False, '''func start(f: AtomicInt, e: Bool) -> Int {
    val h = spawn("t") {
        f.set(1)
        return 1
    }
    if e { return 0 }
    return await h
}
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    val q = start(f, true)
    var n = 0
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
    'te_turns_not': (False, '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    for k in range(2) {
        val h = spawn("t") {
            val z = f.add(1)
            return 1
        }
    }
    var n = 0
    if f.get() < 2 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
'''),
}
# Whole programs, of which the block asks something (HEAD and BLOCKS are not used): a turn that
# is not followed to its end, and a copy that does nothing on one way or for one call.
WHOLE = {
    'qu_one_way': (True, '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
func rec(n: Int) -> Int {
    if n < 2 { return n }
    return rec(n - 1) + rec(n - 2)
}
object W {
    val p: shared Page
    val f: Bool
    init(p: shared Page, f: Bool) {
        self.p = p
        self.f = f
    }
    copy { if self.f { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } } }
}
func work(b: W) {
    for i in range(4) parallel {
        if b.f { println("{rec(24)}") }
        val c = b
    }
}
func main() {
    var f = false
    if Time.now_ms() % 2 == 1 { f = true }
    work(W(shared Page(), f))
}
'''),
    'qu_lock': (True, '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
func rec(n: Int) -> Int {
    if n < 2 { return n }
    return rec(n - 1) + rec(n - 2)
}
object W {
    val p: shared Page
    val f: Bool
    init(p: shared Page, f: Bool) {
        self.p = p
        self.f = f
    }
    copy { if self.f { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } } }
}
func work(m: Mutex[Int], b: W) {
    for i in range(4) parallel {
        if m.lock().get() > 2 {
            val q = rec(24 + i % 2)
            if q == 0 { println("x") }
        }
        val c = b
    }
}
func main() {
    var f = false
    if Time.now_ms() % 2 == 1 { f = true }
    val m = Mutex(0)
    if f { m.lock().set(5) }
    work(m, W(shared Page(), f))
}
'''),
    'qu_two_calls': (True, '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
func rec(n: Int) -> Int {
    if n < 2 { return n }
    return rec(n - 1) + rec(n - 2)
}
object W {
    val p: shared Page
    val f: Bool
    init(p: shared Page, f: Bool) {
        self.p = p
        self.f = f
    }
    copy { if self.f { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } } }
}
func work(b: W) {
    for i in range(4) parallel {
        if b.f {
            val q = rec(24 + i % 2)
            if q == 0 { println("x") }
        }
        val c = b
    }
}
func main() {
    work(W(shared Page(), false))
    val f = true
    work(W(shared Page(), f))
}
'''),
    'qu_two_calls_not': (False, '''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
func rec(n: Int) -> Int {
    if n < 2 { return n }
    return rec(n - 1) + rec(n - 2)
}
object W {
    val p: shared Page
    val f: Bool
    init(p: shared Page, f: Bool) {
        self.p = p
        self.f = f
    }
    copy { if self.f { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } } }
}
func work(b: W) {
    for i in range(4) parallel {
        if b.f {
            val q = rec(24 + i % 2)
            if q == 0 { println("x") }
        }
        val c = b
    }
}
func main() {
    work(W(shared Page(), false))
    val f = false
    work(W(shared Page(), f))
}
'''),
}
GAPS = {"nv_spin", "qu_two_calls_not", "ts_main_sets_1", "pv_global_not", "ways_not", "mw_own_not", "wr_c", "rd_first_not", "rd_last_not",
        "rd_in_copy_not", "rd_in_drop_not", "rd_whole_not", "rd_whole_kept_not", "rd_part_not"}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory() as tmp:
        def one(item):
            name, block = item
            race, body = WHOLE[name] if name in WHOLE else PROGRAMS[name]
            source = body if name in WHOLE else HEAD.replace("%s", BLOCKS[block]) + body
            path = os.path.join(tmp, "%s_%s.iron" % (name, block.replace(" ", "_")))
            with open(path, "w") as f:
                f.write(source)
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if (p.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
                return "%s, %s: %s\n%s" % (name, block, (p.stdout + p.stderr)[:600], source)
            gap = name in GAPS
            if bool(codes) != (race != gap):
                return "%s, %s: %s\n%s" % (name, block, "a gap that is closed" if gap else "refused" if codes else "accepted", source)
            return None
        all_of = [(name, block) for name in PROGRAMS for block in BLOCKS] + [(name, "its own") for name in WHOLE]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(one, all_of) if b]
    for b in bad:
        print(b)
    print("turn_shared_matrix %s: %d loops, %d wrong" % ("FAILED" if bad else "OK", len(all_of), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
