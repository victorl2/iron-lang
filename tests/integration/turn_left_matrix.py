#!/usr/bin/env python3
"""What the follow up of turns did not reach before (#4284).

A wait that counts its rounds, Floats in lists and in text, a task that outlives the lock
it was started under, two clocks in one condition, a reading that is asked about twice, a map of task handles with a key that
a name has, and a loop that `main` comes to more than once. Each program is checked with
the borrow checker off:

    == race NAME       two turns can use one object at once: refused with E0379, nothing else
    == right NAME      no two can: accepted
    == gap race NAME   a race that is accepted; `gap right`: a correct loop that is refused.
                       Take the word `gap` off with the fix.

A spawn copies what the task uses, so the `copy` block of `W` runs where the task is
started, under the locks that are held there. A task that uses `q.b` of a `shared Hold`
copies it where it runs.

Usage: turn_left_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import atomic
import time
import io
import string
object Page {
    var n: Int
    var xs: [Int]
    init() {
        self.n = 0
        self.xs = [1, 2]
    }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
object D {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    drop { self.p.n += 1 }
}
object Hold {
    val b: W
    init(b: W) { self.b = b }
}
'''
PROGRAMS = r'''
== race wait that counts
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 2 { tries += 1 }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race wait that does not count
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        while f.get() < 2 { }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== right wait that counts
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 3 { tries += 1 }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race float list
func run(b: W) {
    for i in range(3) parallel {
        var a = [0.0]
        for k in range(200000) { a[0] += 0.5 }
        if a[0] == 100000.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right float list
func run(b: W) {
    for i in range(3) parallel {
        var a = [0.0]
        for k in range(200000) { a[0] += 0.5 }
        if a[0] == 100001.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race float printed
func run(b: W) {
    for i in range(3) parallel {
        if "{Float(i)}".len() < 5 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race to_float_or
func run(b: W) {
    for i in range(3) parallel {
        if "{i}.5".to_float_or(9.0) < 2.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race lock outlived returned
func go(b: W, m: Mutex[Int]) -> Task[Int] {
    val g = m.lock()
    val t = spawn("a") {
        val c = b
        return 1
    }
    return t.take()
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val t = go(b, m)
        val x = await t
    }
}
func main() { run(W(shared Page())) }
== race lock outlived unnamed
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val g = m.lock()
        spawn("a") { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right named no value
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val g = m.lock()
        val t = spawn("a") { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() > Time.now_ms() { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock against parameter
func run(b: W, n: Int) {
    for i in range(3) parallel {
        if Time.now_ms() > n { val c = b }
    }
}
func main() { run(W(shared Page()), Int(Time.now_ms()) + 1) }
== right never below zero
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() < 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap right one drop
func run(b: W) {
    for i in range(3) parallel {
        if i == 0 { val d = D(b.p) }
    }
}
func main() { run(W(shared Page())) }
== race two drops
func run(b: W) {
    for i in range(3) parallel {
        if i < 2 { val d = D(b.p) }
    }
}
func main() { run(W(shared Page())) }
== right called twice
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        if f.add(1) == 5 { val c = b }
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f)
    run(b, f)
}
== right called twice flag
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        if f.get() == 3 { val c = b }
        if i == 0 { f.set(2) }
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f)
    run(b, f)
}
== gap right task in turn beside atomic never
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        val t = spawn("a") { val z = f.get() }
        if f.get() == 3 { val c = b }
        if i == 0 { f.set(2) }
    }
}
func main() { run(W(shared Page()), AtomicInt.new(0)) }
== race outlived returned no value
func go(b: W, m: Mutex[Int]) -> Task[Void] {
    val g = m.lock()
    val t = spawn("a") { val c = b }
    return t.take()
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val t = go(b, m)
        await t
    }
}
func main() { run(W(shared Page())) }
== gap right awaited under lock no value
func go(b: W, m: Mutex[Int]) {
    val g = m.lock()
    val t = spawn("a") { val c = b }
    await t
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel { go(b, m) }
}
func main() { run(W(shared Page())) }
== race outlived list
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") { val c = b }
            hs.push(t.take())
        }
    }
}
func main() { run(W(shared Page())) }
== race outlived optional
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var h: Task[Void]? = null
        {
            val g = m.lock()
            val t = spawn("a") { val c = b }
            h = t.take()
        }
    }
}
func main() { run(W(shared Page())) }
== right list cleared in the lock
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") { val c = b }
            hs.push(t.take())
            hs.clear()
        }
    }
}
func main() { run(W(shared Page())) }
== race guard after handle
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val t = spawn("a") { val c = b }
        val g = m.lock()
    }
}
func main() { run(W(shared Page())) }
== race the task copies under another lock
func go(b: W, m: Mutex[Int], k: Mutex[Int]) -> Task[Void] {
    val g = k.lock()
    val t = spawn("a") { 
        val q = m.lock()
        val c = b }
    return t.take()
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val t = go(b, m, k)
        await t
    }
}
func main() { run(W(shared Page())) }
== race handle declared before the guard
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var h: Task[Void]? = null
        val g = m.lock()
        val t = spawn("a") { val c = b }
        h = t.take()
    }
}
func main() { run(W(shared Page())) }
== right guard declared before the handle
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val g = m.lock()
        var h: Task[Void]? = null
        val t = spawn("a") { val c = b }
        h = t.take()
    }
}
func main() { run(W(shared Page())) }
== race the task in a list copies under another lock
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = k.lock()
            val t = spawn("a") {
                val q = m.lock()
                val c = b
            }
            hs.push(t.take())
        }
    }
}
func main() { run(W(shared Page())) }
== race unnamed in a callee
func go(p: shared Page, m: Mutex[Int]) {
    val g = m.lock()
    spawn("a") { p.n += 1 }
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel { go(b.p, m) }
}
func main() { run(W(shared Page())) }
== race reads only
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            if i == 0 { val c = b }
            val t = spawn("a") { val x = b.p.n + 1 }
            hs.push(t.take())
        }
    }
}
func main() { run(W(shared Page())) }
== race outlived list after an atomic
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") { if f.get() > 1 { val c = b } }
            hs.push(t.take())
        }
        val z = f.add(1)
    }
}
func main() { run(W(shared Page())) }
== race the copy is made at the start, one turn in the task
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") { if i == 1 { val c = b } }
            hs.push(t.take())
        }
        val z = f.add(1)
    }
}
func main() { run(W(shared Page())) }
== race counts and reads the counter
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 2 { tries += 1 }
        val x = b.p.n
        if tries > 1000 { println("slow") }
    }
}
func main() { run(W(shared Page())) }
== right counts and reads the counter
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 3 { tries += 1 }
        val x = b.p.n
        if tries > 1000 { println("slow") }
    }
}
func main() { run(W(shared Page())) }
== gap race counts breaks off
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(4) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 4 { 
            tries += 1 
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race counts in a loop with a sleep
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(4) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var tries = 0
        while f.get() < 3 { 
            tries += 1 
            if tries % 100 == 0 { Time.sleep(1) }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race wait function that gives the count
func wait(f: AtomicInt, n: Int) -> Int {
    var tries = 0
    while f.get() < n { tries += 1 }
    return tries
}
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(4) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        val t = wait(f, 3)
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== right wait function that gives the count
func wait(f: AtomicInt, n: Int) -> Int {
    var tries = 0
    while f.get() < n { tries += 1 }
    return tries
}
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(4) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        val t = wait(f, 4)
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race float list sorted
func run(b: W) {
    for i in range(3) parallel {
        var a = [3.5, 1.5, 2.5]
        for k in range(200000) { a[0] += 0.5
            if k == 100 { a.reverse() } }
        if a[0] > 50.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race float field list
object S { var xs: [Float] 
    init() { self.xs = [0.0, 0.0] } }
func run(b: W) {
    for i in range(3) parallel {
        var s = S()
        for k in range(200000) { s.xs[1] = s.xs[1] + 0.25 }
        if s.xs[1] == 50000.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right float field list
object S { var xs: [Float] 
    init() { self.xs = [0.0, 0.0] } }
func run(b: W) {
    for i in range(3) parallel {
        var s = S()
        for k in range(200000) { s.xs[1] = s.xs[1] + 0.25 }
        if s.xs[0] == 50000.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race float32 list
func run(b: W) {
    for i in range(3) parallel {
        var a: [Float32] = [Float32(0.0)]
        for k in range(200000) { a[0] = a[0] + Float32(0.5) }
        if a[0] == Float32(100000.0) { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right sorted in the rounds
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0, 1.0]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if a[0] == 5.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap race sorted in the rounds
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0, 1.0]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if a[0] == 1.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race pushed
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0]
        for k in range(200000) { if k == 150000 { a.push(Float(k)) } }
        if a[1] == 150000.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap race sum of floats
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        for k in range(200000) { a[0] += 1.0 }
        if a.sum() == 200003.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race printed short
func run(b: W) {
    for i in range(3) parallel {
        if "{Float(i) + 0.5}".len() == 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right printed short
func run(b: W) {
    for i in range(3) parallel {
        if "{Float(i) + 0.5}".len() == 4 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right one printed
func run(b: W) {
    for i in range(3) parallel {
        if "{Float(i + 9)}".len() == 1 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race float32 to_string
func run(b: W) {
    for i in range(3) parallel {
        if (Float32(i) + Float32(0.1)).to_string().len() == 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right to_float_or
func run(b: W) {
    for i in range(3) parallel {
        if "{i}.5".to_float_or(9.0) < 1.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race to_float_or default
func run(b: W) {
    for i in range(3) parallel {
        if "{i}x".to_float_or(9.0) == 9.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race to_float match
func run(b: W) {
    for i in range(3) parallel {
        match "{i}.25".to_float() {
            Result.Ok(x) -> { if x < 2.0 { val c = b } }
            Result.Err(e) -> { }
        }
    }
}
func main() { run(W(shared Page())) }
== right to_float match
func run(b: W) {
    for i in range(3) parallel {
        match "{i}.25".to_float() {
            Result.Ok(x) -> { if x < 1.0 { val c = b } }
            Result.Err(e) -> { }
        }
    }
}
func main() { run(W(shared Page())) }
== race two clocks modulo
func run(b: W) {
    for i in range(3) parallel {
        if (Time.now_ms() + Time.now_ns()) % 2 == 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks scaled
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() / 1000000 == Time.now_ms() { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks less
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() < Time.now_ms() * 1000000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock against untold parameter
func run(b: W, n: Int) {
    for i in range(3) parallel {
        if Time.now_ms() > n { val c = b }
    }
}
func main(args: [String]) { 
    for k in range(args.len()) { run(W(shared Page()), args[k].len()) } }
== race clock against deadline no main
func run(b: W, until: Int) {
    for i in range(3) parallel {
        if Time.now_ms() < until { val c = b }
    }
}
== race ns against deadline no main
func run(b: W, until: Int) {
    for i in range(3) parallel {
        if Time.now_ns() / 1000000 < until { val c = b }
    }
}
== race two clocks after an atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        if z < 3 and Time.now_ns() > Time.now_ms() * 2 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks both sides in main
func run(b: W) {
    val f = AtomicInt.new(0)
    val t = Time.now_ms()
    val u = Time.now_ns()
    for i in range(3) parallel {
        val z = f.add(1)
        if z < 3 and Time.now_ns() - u > Time.now_ms() - t { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks products
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() - Time.now_ms() * 1000000 < 500000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks per turn
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() % 3 == i and Time.now_ns() % 2 == 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks with the number of the turn
func run(b: W) {
    for i in range(3) parallel {
        if (Time.now_ms() + Time.now_ns()) % 3 == i { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race two clocks compared per turn
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() > Time.now_ms() * 1000000 + i { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock per turn against parameter
func run(b: W, n: Int) {
    for i in range(3) parallel {
        if Time.now_ms() > n + i { val c = b }
    }
}
== race clock against parameter both turns differ
func run(b: W, n: Int) {
    for i in range(2) parallel {
        if i == 0 and Time.now_ms() > n { val c = b }
        if i == 1 and Time.now_ms() < n { val c = b }
    }
}
== race ns against n and ms
func run(b: W, n: Int) {
    for i in range(2) parallel {
        if i == 0 and Time.now_ns() > n { val c = b }
        if i == 1 and Time.now_ms() < n { val c = b }
    }
}
== right ms is never above ns
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() * 1000000 > Time.now_ns() + i { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ns may be below the next ms
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ns() + i < Time.now_ms() * 1000000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right ns of main
func run(b: W) {
    val t = Time.now_ns()
    for i in range(3) parallel {
        if Time.now_ms() < t / 1000000 - i { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ns of main
func run(b: W) {
    val t = Time.now_ns()
    for i in range(3) parallel {
        if Time.now_ms() > t / 1000000 + i { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock and a lock
func run(b: W) {
    val m = Mutex(0)
    for i in range(3) parallel {
        var z = 0
        { 
            val g = m.lock()
            z = g.get() 
            g.set(z + 1)
        }
        if z < 2 and Time.now_ms() % 7 == 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock all turns
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        if z < 3 and Time.now_ms() % 7 == 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right clock below zero in a name
func run(b: W) {
    for i in range(3) parallel {
        val t = Time.now_ms()
        if t < 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right clock remainder
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() % 3 > 2 or Time.now_ms() % 3 == -1 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock remainder
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() % 3 >= 2 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock remainder negated
func run(b: W) {
    for i in range(3) parallel {
        if 0 <= Time.now_ms() % 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right clock half of a remainder
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() % 5 / 2 == 3 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock half of a remainder
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() % 5 / 2 == 2 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race clock zero
func run(b: W) {
    for i in range(3) parallel {
        if 1 > Time.now_ms() { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right called twice to three
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        val z = f.add(1)
        if z == 5 { val c = b }
        if z == 9 { val c = b }
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f)
    run(b, f)
}
== race called three times
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        val z = f.add(1)
        if z == 5 { val c = b }
        if z > 7 { val c = b }
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    for k in range(3) { run(b, f) }
}
== race last writer decides
func run(b: W, f: AtomicInt, g: AtomicInt) {
    for i in range(3) parallel {
        if g.get() == 1 { val c = b }
        f.set(i)
    }
    if f.get() == 1 { g.set(1) }
}
func main() {
    val f = AtomicInt.new(0)
    val g = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f, g)
    run(b, f, g)
}
== right last writer never
func run(b: W, f: AtomicInt, g: AtomicInt) {
    for i in range(3) parallel {
        if g.get() == 1 { val c = b }
        f.set(5)
    }
    if f.get() == 6 { g.set(1) }
}
func main() {
    val f = AtomicInt.new(0)
    val g = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f, g)
    run(b, f, g)
}
== right under a lock twice
func run(b: W, m: Mutex[Int]) {
    for i in range(3) parallel {
        var z = 0
        {
            val g = m.lock()
            z = g.get()
            g.set(z + 1)
        }
        if z == 4 { val c = b }
    }
}
func main() {
    val m: Mutex[Int] = Mutex(0)
    val b = W(shared Page())
    run(b, m)
    run(b, m)
}
== race main branches between
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        if f.get() > 9 { val c = b }
        val z = f.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f)
    if f.get() == 3 { f.set(10) }
    run(b, f)
}
== race clock decides in the first
func run(b: W, f: AtomicInt) {
    for i in range(3) parallel {
        if f.get() > 9 { val c = b }
        if Time.now_ms() % 2 == 0 { f.set(10) }
    }
}
func main() {
    val f = AtomicInt.new(0)
    val b = W(shared Page())
    run(b, f)
    run(b, f)
}
== race map other removed by name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put(1, t.take())
    val q = 2
    m.remove(q)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== right map removed by name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put(1, t.take())
    val q = 1
    m.remove(q)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== race map other removed calculated
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put(1, t.take())
    val q = 1
    m.remove(q * 2 + 1)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== right map removed calculated
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put(3, t.take())
    val q = 1
    m.remove(q * 2 + 1)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== race map other put by name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    for k in range(2) {
        val t = spawn("a") { return f.add(1) }
        m.put(k, t.take())
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== right map same put by name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    for k in range(2) {
        val t = spawn("a") { return f.add(1) }
        m.put(k / 2, t.take())
    }
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== race map string name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[String, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put("a", t.take())
    val q = "b"
    m.remove(q)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== right map string name
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[String, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put("a", t.take())
    val q = "a"
    m.remove(q)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== gap race map untold key
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func run(k: Int) {
    val f = AtomicInt.new(0)
    var n = 0
    var m: Map[Int, Task[Int]] = Map()
    val t = spawn("a") { return f.add(1) }
    m.put(1, t.take())
    m.remove(k)
    if f.get() == 0 { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
func main() { run(Int(Time.now_ms() % 3) + 1) }
== race two bounds of one reading, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        if t > 2 and t < 1000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right two bounds that no number is between, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        if t > 1000 and t < 900 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap right the later reading is not lower, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        val u = Time.now_ms()
        if u < t { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap race two clocks that the turns read in another order, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        var t = 0
        var u = 0
        if i % 2 == 0 {
            t = Time.now_ms()
            u = Time.now_ns()
        } else {
            u = Time.now_ns()
            t = Time.now_ms()
        }
        val z = f.add(1)
        if u > 5000 and t > 7 and t < 1000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race a remainder and a bound, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        if t > 2 { if t % 2 == 0 { val c = b } }
    }
}
func main() { run(W(shared Page())) }
== right a remainder and the same remainder, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        if t % 2 == 1 { if t % 2 == 0 { val c = b } }
    }
}
func main() { run(W(shared Page())) }
== right of two turns one is before the other, and atomic
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        val z = f.add(1)
        val t = Time.now_ms()
        if t > 2 and t < 1000 and z == 1 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right a task past one lock takes another
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        var h: Task[Void]? = null
        {
            val g = m.lock()
            val t = spawn("a") {
                val l = k.lock()
                val c = q.b
            }
            h = t.take()
        }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right tasks in a list past one lock take another
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") {
                {
                    val l = k.lock()
                    val c = q.b
                }
                {
                    val l = k.lock()
                    val d = q.b
                }
            }
            hs.push(t.take())
            val u = spawn("a") {
                val l = k.lock()
                val c = q.b
            }
            hs.push(u.take())
        }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right a task that ends under the guard, before one that does not
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        var h: Task[Void]? = null
        val g = m.lock()
        val t = spawn("a") { val c = q.b }
        val u = spawn("a") { val z = f.add(1) }
        h = u.take()
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race the other one of two tasks is past the guard
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        var h: Task[Void]? = null
        val g = m.lock()
        val u = spawn("a") { val z = f.add(1) }
        val t = spawn("a") { val c = q.b }
        h = t.take()
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race a name that had another task before
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        var h: Task[Void]? = null
        {
            val g = m.lock()
            val t = spawn("a") {
                val l = k.lock()
                val x = 1
            }
            h = t.take()
            h = null
            val u = spawn("a") { val c = q.b }
            h = u.take()
        }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right a wait that does its part in the first round
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        var n = 0
        while f.get() < 3 {
            if n == 0 { val z = f.add(1) }
            n += 1
        }
        if n == 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right a wait that says something in each round
func wait(f: AtomicInt, h: AtomicInt) -> Int {
    var n = 0
    while h.get() == 0 {
        f.set(1)
        n += 1
    }
    return n
}
func run(b: W) {
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            if wait(f, h) == 0 { val c = b }
        } else {
            while f.get() == 0 { }
            h.set(1)
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== race turns that waited at all
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        var n = 0
        val z = f.add(1)
        while f.get() < 3 { n += 1 }
        if n > 0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race a task with no lock at its start, late
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        val t = spawn("a") {
            val l = k.lock()
            val c = q.b
        }
        if i == 0 {
            while f.get() < 1 { }
            val u = spawn("b") { val d = q.b }
        }
        val z = f.add(1)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race a group that was made before the guard waits after it
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val w = TaskGroup()
        val g = m.lock()
        spawn("a", w) { val d = q.b }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right a group that was made after the guard waits before it
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = m.lock()
        val w = TaskGroup()
        spawn("a", w) { val d = q.b }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race a pool that was made before the guard waits after it
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val w = Pool("x", 3)
        val g = m.lock()
        spawn("a", w) { val d = q.b }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
'''


def programs():
    for part in re.split(r"(?m)^== ", PROGRAMS)[1:]:
        name, text = part.split("\n", 1)
        words = name.split()
        gap = words[0] == "gap"
        race = words[gap] == "race"
        yield name, race != gap, HEAD + text


def main():
    ironc = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as folder:
        def wrong(item):
            k, (name, refused, text) = item
            path = os.path.join(folder, "p%d.iron" % k)
            with open(path, "w") as f:
                f.write(text)
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if codes == ({"E0379"} if refused else set()) and bool(codes) == (p.returncode != 0):
                return None
            return "%s: %s\n%s" % (name, sorted(codes) or p.returncode, text[len(HEAD):])
        all_of = list(programs())
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            bad = [b for b in pool.map(wrong, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    kinds = [name.split()[0] for name, _, _ in all_of]
    print("turn_left_matrix %s: %d races, %d correct programs, %d gaps, %d wrong" % (
        "FAILED" if bad else "OK", kinds.count("race"), kinds.count("right"), kinds.count("gap"), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
