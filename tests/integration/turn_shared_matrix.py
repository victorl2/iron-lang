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
loop that asks more than is followed, and changes something that the turns ask about. ts_: a task that reads what comes after it.

GAPS are correct loops that are refused (#4215). Take a line off with the fix.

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
GAPS = {"qu_two_calls_not", "ts_main_sets_1", "pv_global_not", "ways_not", "ls_two_sets_not", "mw_own_not", "wr_c"}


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
