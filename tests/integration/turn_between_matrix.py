#!/usr/bin/env python3
"""What turns do between a start and an end, late in a wait, and in a second call (#4306).

A wait that gives up after many rounds, a task that runs between its start and its end or that
a called function leaves behind a lock, a loop that is called again with what another order or
another input of `main` left, and Floats that are added up or sorted late in a long loop. Each
program is checked with the borrow checker off:

    == race NAME       two turns can use one object at once: refused with E0379, nothing else
    == closure NAME    a closure that runs in a task changes what the turns share: E0208 alone
    == right NAME      no two can: accepted
    == gap race NAME   a race that is accepted; `gap right`: a correct loop that is refused.
                       Take the word `gap` off with the fix.

The first lines of every program are those of turn_left_matrix.py: the `copy` block of `W` and
the `drop` block of `D` write the page that `b` shares with every turn.

Usage: turn_between_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

import turn_left_matrix

PROGRAMS = r'''
== race gives up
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
        while f.get() < 3 {
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race gives up in the condition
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
        while f.get() < 3 and tries < 100000 { tries += 1 }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race gives up in a for
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        for k in range(100000) {
            if f.get() == 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race gives up and returns
func wait(f: AtomicInt) -> Bool {
    var tries = 0
    while f.get() < 3 {
        tries += 1
        if tries > 100000 { return false }
    }
    return true
}
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        val w = wait(f)
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race gives up and then writes
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() < 1 {
                tries += 1
                if tries > 100000 { break }
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== right gives up and looks why
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() < 1 {
                tries += 1
                if tries > 100000 { break }
            }
            if tries <= 100000 { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== right gives up and asks again
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() < 1 {
                tries += 1
                if tries > 100000 { break }
            }
            if f.get() == 1 { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== right gives up returns false
func wait(f: AtomicInt) -> Bool {
    var tries = 0
    while f.get() < 1 {
        tries += 1
        if tries > 100000 { return false }
    }
    return true
}
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            if wait(f) { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== right never gives up
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() < 1 {
                tries += 1
                if tries < 0 { break }
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== race second call other input
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { run(b, f, 3) }
    run(b, f, 1)
}
== right second call other input
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 11 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { run(b, f, 3) }
    run(b, f, 1)
}
== race second call other input always
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    run(b, f, 3)
    run(b, f, 1)
}
== race second loop other input
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel { val z = f.add(n) }
    for i in range(3) parallel {
        val z = f.add(1)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { run(b, f, 3) } else { run(b, f, 1) }
}
== race waits and writes twice
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(2) parallel {
        if h.get() == 1 { val c = b }
        if i == 0 { f.set(1) }
        if i == 1 { while f.get() == 0 { h.set(1) } }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== race asks and writes twice
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(2) parallel {
        if h.get() == 1 { val c = b }
        if i == 0 { f.set(1) }
        if i == 1 { if f.get() == 0 { h.set(1) } }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== right waits and writes twice
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(2) parallel {
        if h.get() == 2 { val c = b }
        if i == 0 { f.set(1) }
        if i == 1 { while f.get() == 0 { h.set(1) } }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== race lock taken again
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        var h: Task[Void]? = null
        {
            val g = m.lock()
            val t = spawn("a") { val d = q.b }
            h = t.take()
        }
        {
            val g = m.lock()
            h = null
        }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race lock taken again awaited
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        var hs: [Task[Void]] = []
        {
            val g = m.lock()
            val t = spawn("a") { val d = q.b }
            hs.push(t.take())
        }
        {
            val g = m.lock()
            hs.clear()
        }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right one lock all the time
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = m.lock()
        var h: Task[Void]? = null
        {
            val t = spawn("a") { val d = q.b }
            h = t.take()
        }
        h = null
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race captured var changed between
func run(q: shared Hold) {
    val m: Mutex[Int] = Mutex(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        var k = 0
        val t = spawn("a") { if f.get() == 1 { val d = q.b } }
        f.set(1)
        f.set(0)
        await t
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right never set between
func run(q: shared Hold) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        val t = spawn("a") { if f.get() == 1 { val d = q.b } }
        f.set(2)
        f.set(0)
        await t
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race spawn in the turn under a lock
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        spawn("a") { val d = q.b }
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race spawn in a function under a lock
func go(q: shared Hold) { spawn("a") { val d = q.b } }
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        go(q)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right task in a function awaited under a lock
func go(q: shared Hold) {
    val t = spawn("a") { val d = q.b }
    await t
}
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        go(q)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== gap race extern chooses
extern func far(i: Int) -> Bool
func run(b: W) {
    for i in range(3) parallel { if far(i) { val c = b } }
}
func main() { run(W(shared Page())) }
== race floats summed late
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        for k in range(200000) { a[0] += 1.0 }
        if a.sum() == 200003.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right floats summed late
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        for k in range(200000) { a[0] += 1.0 }
        if a.sum() == 200004.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race floats sorted late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0, 1.0]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if a[0] == 1.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right floats sorted late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0, 1.0]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if a[0] == 5.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ints sorted late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5, 1]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if a[0] == 1 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ints sum late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5, 1]
        for k in range(200000) { if k == 150000 { a[0] = a.sum() } }
        if a[0] == 6 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race floats mapped late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5.0, 1.0]
        for k in range(200000) { if k == 150000 { a = a.map(func(x: Float) -> Float { return x + 1.0 }) } }
        if a[0] == 6.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ints mapped late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5, 1]
        for k in range(200000) { if k == 150000 { a = a.map(func(x: Int) -> Int { return x + 1 }) } }
        if a[0] == 6 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ints filtered late
func run(b: W) {
    for i in range(3) parallel {
        var a = [5, 1]
        for k in range(200000) { if k == 150000 { a = a.filter(func(x: Int) -> Bool { return x < 3 }) } }
        if a[0] == 1 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap right guard in a function
func go(b: W, m: Mutex[Int]) {
    val g = m.lock()
    val d = b
}
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel { go(b, m) }
}
func main() { run(W(shared Page())) }
== gap right guard and defer
func cp(b: W) { val c = b }
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val g = m.lock()
        defer cp(b)
    }
}
func main() { run(W(shared Page())) }
== right one turn drops
func run(b: W) {
    for i in range(3) parallel {
        if i == 0 { val d = D(b.p) }
    }
}
func main() { run(W(shared Page())) }
== right drops under a lock
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val g = m.lock()
        val d = D(b.p)
    }
}
func main() { run(W(shared Page())) }
== race drops after a lock
func run(b: W) {
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        val d = D(b.p)
        val g = m.lock()
    }
}
func main() { run(W(shared Page())) }
== gap right a sum of the clock
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() + 4 < 2 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race a sum of the clock
func run(b: W) {
    for i in range(3) parallel {
        if Time.now_ms() + 4 < 2000 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== closure given to a spawner
func go(f: func() -> Void) { spawn("a") { f() } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== race spawn two deep
func go(q: shared Hold) { spawn("a") { val d = q.b } }
func via(q: shared Hold) { go(q) }
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        via(q)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race spawn in a method
object S { val n: Int
 init() { self.n = 0 } 
 readonly func go(q: shared Hold) { spawn("a") { val d = q.b } } }
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    val s = S()
    for i in range(2) parallel {
        val g = k.lock()
        s.go(q)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race spawn in an interface method
interface I { readonly func go(q: shared Hold) }
object S impl I { val n: Int
 init() { self.n = 0 } 
 readonly func go(q: shared Hold) { spawn("a") { val d = q.b } } }
func run(q: shared Hold, s: I) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        s.go(q)
    }
}
func main() { run(shared Hold(W(shared Page())), S()) }
== race spawn in a lambda of the function
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    val f = func() { spawn("a") { val d = q.b } }
    for i in range(2) parallel {
        val g = k.lock()
        f()
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race spawn in a given function
func run(q: shared Hold, f: func(shared Hold) -> Void) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        f(q)
    }
}
func go(q: shared Hold) { spawn("a") { val d = q.b } }
func main() { run(shared Hold(W(shared Page())), go) }
== right handle returned and awaited
func go(q: shared Hold) -> Task[Void] {
    val t = spawn("a") { val d = q.b }
    return t.take()
}
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        val h = go(q)
        await h
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right handle returned ends first
func go(q: shared Hold) -> Task[Void] {
    val t = spawn("a") { val d = q.b }
    return t.take()
}
func run(q: shared Hold) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        val h = go(q)
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== right spawn beside own page
func go(q: shared Hold) { spawn("a") { val d = q.b } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        go(shared Hold(W(shared Page())))
    }
}
func main() { run() }
== right spawn only prints
func go(i: Int) { spawn("a") { println("{i}") } }
func run(b: W) {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        go(i)
        val c = b
    }
}
func main() { run(W(shared Page())) }
== race var of the task changed between
func run(q: shared Hold) {
    for i in range(2) parallel {
        var k = 0
        val t = spawn("a") { if k == 1 { val d = q.b } }
        k = 1
        k = 0
        await t
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race var of the task changed between atomics
func run(q: shared Hold) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        var k = 0
        val t = spawn("a") { if k == 1 { val d = q.b } }
        k = 1
        val z = f.get()
        k = 0
        await t
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== race sleep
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
        while f.get() < 3 {
            Time.sleep(1)
            tries += 1
            if tries > 5000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race sleep last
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
        while f.get() < 3 {
            tries += 1
            if tries > 5000 { break }
            Time.sleep(1)
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race while true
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
        while true {
            if f.get() == 3 { break }
            tries += 1
            if tries == 200000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race down
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var left = 300000
        while f.get() < 3 and left > 0 { left -= 1 }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race million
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
        while f.get() < 3 {
            tries += 1
            if tries > 1000000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race two counters
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var a = 0
        var n = 0
        while f.get() < 3 {
            a += 1
            if a == 1000 {
                a = 0
                n += 1
                if n == 50 { break }
            }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race clock
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        val s = Time.now_ms()
        while f.get() < 3 {
            if Time.now_ms() - s > 1000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race clock and count
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        val s = Time.now_ms()
        var tries = 0
        while f.get() < 3 {
            tries += 1
            if tries % 1000 == 0 and Time.now_ms() - s > 1000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race nested
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var n = 0
        while f.get() < 3 and n < 100 {
            for k in range(1000) { if f.get() == 3 { break } }
            n += 1
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race helper
func full(f: AtomicInt) -> Bool { return f.get() == 3 }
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
        while not full(f) {
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race cas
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
        while not f.compare_and_set(3, 4) {
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race given limit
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
        val most = 100000
        while f.get() < 3 {
            tries += 1
            if tries > most { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race prints then gives up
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
        while f.get() < 3 {
            tries += 1
            if tries == 1000 { println("slow") }
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race flag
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
        var go = true
        while go {
            tries += 1
            go = f.get() < 3 and tries < 100000
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race float counter
func run(b: W) {
    val f = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        val z = f.add(1)
        var t = 0.0
        while f.get() < 3 {
            t += 0.5
            if t > 50000.0 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race mutex
func run(b: W) {
    val f: Mutex[Int] = Mutex(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.lock()
            g.set(g.get() + 1)
        }
        var tries = 0
        while f.lock().get() < 3 {
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race rwlock
func run(b: W) {
    val f: RWLock[Int] = RWLock(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.write()
            g.set(g.get() + 1)
        }
        var tries = 0
        while f.read().get() < 3 {
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race guard
func run(b: W) {
    val f: Mutex[Int] = Mutex(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.lock()
            g.set(g.get() + 1)
        }
        var tries = 0
        while true {
            {
                val g = f.lock()
                if g.get() == 3 { break }
            }
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race rw guard
func run(b: W) {
    val f: RWLock[Int] = RWLock(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.write()
            g.set(g.get() + 1)
        }
        var tries = 0
        while true {
            {
                val g = f.read()
                if g.get() == 3 { break }
            }
            tries += 1
            if tries > 100000 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race handed, gives up
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() == 0 and tries < 90000 { tries += 1 }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== right handed, asks
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() == 0 and tries < 90000 { tries += 1 }
            if tries < 90000 { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== right handed, returns
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() == 0 {
                tries += 1
                if tries > 90000 { f.set(5) }
                if tries > 90001 { break }
            }
            if f.get() == 1 { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== right handed, waits on
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() == 0 {
                tries += 1
                if tries > 90000 { tries = 0 }
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== race handed, gives up second time
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            var n = 0
            while f.get() == 0 {
                tries += 1
                if tries > 9000 {
                    tries = 0
                    n += 1
                }
                if n == 2 { break }
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== right handed, sleeps longer
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            while f.get() == 0 {
                tries += 1
                Time.sleep(tries)
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== right flag says it
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var tries = 0
            var got = false
            while tries < 90000 {
                tries += 1
                if f.get() == 1 {
                    got = true
                    break
                }
            }
            if got { val c = b }
        }
    }
}
func main() { run(W(shared Page())) }
== race million 2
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
        while f.get() < 3 {
            tries += 1
            if tries > 30 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race helper 2
func full(f: AtomicInt) -> Bool { return f.get() == 3 }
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
        while not full(f) {
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race cas 2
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
        while not f.compare_and_set(3, 4) {
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race given limit 2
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
        val most = 3
        while f.get() < 3 {
            tries += 1
            if tries > most { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race prints then gives up 2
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
        while f.get() < 3 {
            tries += 1
            if tries == 1000 { println("slow") }
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race flag 2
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
        var go = true
        while go {
            tries += 1
            go = f.get() < 3 and tries < 3
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race mutex 2
func run(b: W) {
    val f: Mutex[Int] = Mutex(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.lock()
            g.set(g.get() + 1)
        }
        var tries = 0
        while f.lock().get() < 3 {
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race rwlock 2
func run(b: W) {
    val f: RWLock[Int] = RWLock(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.write()
            g.set(g.get() + 1)
        }
        var tries = 0
        while f.read().get() < 3 {
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race guard 2
func run(b: W) {
    val f: Mutex[Int] = Mutex(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.lock()
            g.set(g.get() + 1)
        }
        var tries = 0
        while true {
            {
                val g = f.lock()
                if g.get() == 3 { break }
            }
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race rw guard 2
func run(b: W) {
    val f: RWLock[Int] = RWLock(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(3) parallel {
        {
            val q = m.lock()
            val c = b
        }
        {
            val g = f.write()
            g.set(g.get() + 1)
        }
        var tries = 0
        while true {
            {
                val g = f.read()
                if g.get() == 3 { break }
            }
            tries += 1
            if tries > 3 { break }
        }
        val x = b.p.n
    }
}
func main() { run(W(shared Page())) }
== race plain reads 1
func run(q: shared Hold) {
    for i in range(2) parallel {
        var k = 1
        val t = spawn("a") { if k == 1 { val d = q.b } }
        k = 0
        await t
    }
}
func main() { run(shared Hold(W(shared Page()))) }
== closure closure given two deep to a method
object S { val n: Int
 init() { self.n = 0 }
 readonly func go(k: Int, f: func() -> Void) { spawn("a") { f() } } }
func via(s: S, f: func() -> Void) { s.go(3, f) }
func run() {
    val k: Mutex[Int] = Mutex(0)
    val s = S()
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        val add = func() { total += 1 }
        via(s, add)
    }
}
func main() { run() }
== right closure run in an awaited task
func go(f: func() -> Void) {
    val t = spawn("a") { f() }
    await t
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run in a task whose handle ends
func go(f: func() -> Void) { val t = spawn("a") { f() } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run at once beside a task
func go(f: func() -> Void) {
    f()
    spawn("a") { println("x") }
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure of a task writes what the turn declared
func go(f: func() -> Void) { spawn("a") { f() } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    for i in range(2) parallel {
        val g = k.lock()
        var mine = 0
        go(func() { mine += 1 })
    }
}
func main() { run() }
== closure closure writes its own and then another
func go(f: func() -> Void) { spawn("a") { f() } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        var mine = 0
        go(func() {
            mine += 1
            total += mine
        })
    }
}
func main() { run() }
== race control without the lock
func go(f: func() -> Void) { spawn("a") { f() } }
func run() {
    var total = 0
    for i in range(2) parallel {
        go(func() { total += 1 })
    }
}
func main() { run() }
== race clock chooses the first call
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if Time.now_ms() % 3 == 2 { run(b, f, 3) }
    run(b, f, 1)
}
== race args choose the number
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { f.add(9) }
    run(b, f, 1)
}
== race first call is another loop
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func pre(f: AtomicInt) { for i in range(3) parallel { f.add(3) } }
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { pre(f) }
    run(b, f, 1)
}
== race same input
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 3 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { run(b, f, 1) }
    run(b, f, 1)
}
== right first small
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { run(b, f, 2) }
    run(b, f, 1)
}
== right never
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 and args.len() < 2 { run(b, f, 3) }
    run(b, f, 1)
}
== right negative
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() < 0 { run(b, f, 3) }
    run(b, f, 1)
}
== right two that exclude
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { f.add(9) }
    if args.len() < 2 { run(b, f, 1) }
}
== race two that agree
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { f.add(9) }
    if args.len() > 1 { run(b, f, 1) }
}
== right set back
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { f.add(9) }
    f.set(0)
    run(b, f, 1)
}
== right returns
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 {
        f.add(9)
        return
    }
    run(b, f, 1)
}
== right one task
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 2 { f.add(9) }
    if f.get() == 0 { run(b, f, 1) }
}
== race first argument
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 1 {
        if args[1] == "x" { f.add(9) }
    }
    run(b, f, 1)
}
== right same argument
func run(b: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        val z = f.add(n)
        if z > 8 { val c = b }
    }
}
func main(args: [String]) {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    if args.len() > 1 {
        if args[1] == "x" { f.add(9) }
        if args[1] == "y" { run(b, f, 1) }
    }
}
== race waits and writes twice, other way round
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(2) parallel {
        if h.get() == 1 { val c = b }
        if i == 1 { f.set(1) }
        if i == 0 { while f.get() == 0 { h.set(1) } }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== right waits and counts locals
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(3) parallel {
        val own = i * 10
        if h.get() > 2 { val c = b }
        if i == 2 { f.set(1) }
        if i == 0 {
            while f.get() == 0 { h.set(1) }
            if own == 0 { h.set(2) }
        }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== race waits and its own name decides after
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(3) parallel {
        val own = i * 10
        if h.get() > 2 { val c = b }
        if i == 2 { f.set(1) }
        if i == 0 {
            while f.get() == 0 { h.set(1) }
            if own == 0 { h.set(3) }
        }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    run(b, f, h)
}
== right the wait is taken back
func run(b: W, f: AtomicInt, h: AtomicInt) {
    for i in range(2) parallel {
        if h.get() == 1 { val c = b }
        if i == 1 { f.set(1) }
        if i == 0 { while f.get() == 0 { h.set(2) } }
    }
}
func main() {
    val b = W(shared Page())
    val f = AtomicInt.new(0)
    val h = AtomicInt.new(0)
    run(b, f, h)
    f.set(0)
    h.set(0)
    run(b, f, h)
}
== race elem late
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        for k in range(200000) { a[0] += 1.0 }
        if a[0] == 200001.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race sum soon
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        for k in range(5) { a[0] += 1.0 }
        if a.sum() == 8.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race plain sum
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        if a.sum() == 3.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right plain sum
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        if a.sum() == 4.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race sum in loop
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        var s = 0.0
        for k in range(200000) {
            a[0] += 1.0
            if k == 150000 { s = a.sum() }
        }
        if s == 150004.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right sum in loop
func run(b: W) {
    for i in range(3) parallel {
        var a = [1.0, 2.0]
        var s = 0.0
        for k in range(200000) {
            a[0] += 1.0
            if k == 150000 { s = a.sum() }
        }
        if s == 150003.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race ints elem
func run(b: W) {
    for i in range(3) parallel {
        var a = [1, 2]
        for k in range(200000) { a[0] += 1 }
        if a.sum() == 200003 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== gap race zeros tie
func run(b: W) {
    for i in range(3) parallel {
        var a = [0.0, -0.0]
        for k in range(200000) { if k == 150000 { a.sort() } }
        if 1.0 / a[0] > 0.0 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right rounding of a sum
func run(b: W) {
    for i in range(3) parallel {
        val a = [0.1, 0.2, 0.3]
        if a.sum() == 0.6 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== race rounding of a sum
func run(b: W) {
    for i in range(3) parallel {
        val a = [0.1, 0.2, 0.3]
        if a.sum() > 0.6 { val c = b }
    }
}
func main() { run(W(shared Page())) }
== right an earlier loop in a loop waits
func run(b: W) {
    val a = AtomicInt.new(0)
    
    for j in range(2) {
        val f = AtomicInt.new(0)
        for i in range(2) parallel {
            val x = f.add(1)
            while f.get() < 2 { Time.sleep(1) }
            val y = a.add(i)
        }
    }
    for i in range(2) parallel { if a.get() != 2 { val c = b } }
}
func main() { run(W(shared Page())) }
== right a waiting task has the var of its own turn
func run(b: W) {
    val a = AtomicInt.new(0)
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        var mine = i
        val t = spawn("a") { if mine == 1 { val z = a.add(1) } }
        val x = f.add(1)
        while f.get() < 2 { Time.sleep(1) }
        await t
    }
    for i in range(2) parallel { if a.get() != 1 { val c = b } }
}
func main() { run(W(shared Page())) }
== race the turns of an earlier loop that only counts run in any order
func run(b: W) {
    val last = AtomicInt.new(0)
    for i in range(3) parallel {
        var k = 0
        while k < 5 { k += 1 }
        last.set(last.get() * 10 + i + 1)
    }
    for i in range(2) parallel { if last.get() == 312 { val c = b } }
}
func main() { run(W(shared Page())) }
== race the turns of an earlier loop count and then wait for their number
func run(b: W) {
    val f = AtomicInt.new(0)
    val a = AtomicInt.new(0)
    for i in range(3) parallel {
        var k = 0
        while k < 8 { k += 1 }
        while f.get() != (i + 1) % 3 { Time.sleep(1) }
        val z = f.add(1)
        val y = a.add(k)
    }
    for i in range(2) parallel { if a.get() == 24 { val c = b } }
}
func main() { run(W(shared Page())) }
== right a turn that only counts keeps its own number
func run(b: W) {
    val a = AtomicInt.new(0)
    
    for j in range(2) {
        
        for i in range(2) parallel {
            var k = 0
            while k < 6 { k += 1 }
            val y = a.add(i)
        }
    }
    for i in range(2) parallel { if a.get() != 2 { val c = b } }
}
func main() { run(W(shared Page())) }
== right closure run in a task whose moved handle is awaited
func go(f: func() -> Void) {
    val t = spawn("a") { f() }
    val u = t.take()
    await u
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run in a task of a list that ends
func go(f: func() -> Void) {
    var hs: [Task[Void]] = []
    val t = spawn("a") { f() }
    hs.push(t.take())
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run in a task that a channel waits for
func go(f: func() -> Void) {
    val ch: Channel[Int] = Channel(1)
    spawn("a") { 
        f()
        ch.send(1)
    }
    val x = ch.recv()
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run in a task that an atomic waits for
func go(f: func() -> Void) {
    val done = AtomicBool.new(false)
    spawn("a") {
        f()
        done.set(true)
    }
    while not done.get() { Time.sleep(1) }
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== right closure run in a task that takes the lock
func go(k: Mutex[Int], f: func() -> Void) { spawn("a") { 
    val g = k.lock()
    f() } }
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(k, func() { total += 1 })
    }
}
func main() { run() }
== right closure given on by many calls
func go(f: func() -> Void, n: Int) {
    if n > 0 {
        go(f, n - 1)
        go(f, n - 2)
        go(f, n - 3)
        go(f, n - 4)
        go(f, n - 5)
        go(f, n - 6)
    }
    f()
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 }, 3)
    }
}
func main() { run() }
== gap race a wait counts in a list
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        } else {
            var xs = [0]
            while f.get() < 1 {
                xs[0] += 1
                if xs[0] > 100000 { break }
            }
            val c = b
        }
    }
}
func main() { run(W(shared Page())) }
== race a closure that a task runs by another name
func go(f: func() -> Void) {
    val h = f
    spawn("a") { h() }
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        go(func() { total += 1 })
    }
}
func main() { run() }
== race a closure, and the function returns a number
func go(f: func() -> Void) -> Int {
    spawn("a") { f() }
    return 1
}
func run() {
    val k: Mutex[Int] = Mutex(0)
    var total = 0
    for i in range(2) parallel {
        val g = k.lock()
        val z = go(func() { total += 1 })
    }
}
func main() { run() }
== gap race two turns read before either writes
func run(b: W) {
    val f = AtomicInt.new(0)
    for i in range(3) parallel {
        val s = f.get()
        var k = 0
        while k < 8 { k += 1 }
        f.set(s + 1)
    }
    for i in range(2) parallel { if f.get() == 2 { val c = b } }
}
func main() { run(W(shared Page())) }
'''

def programs():
    for part in re.split(r"(?m)^== ", PROGRAMS)[1:]:
        name, text = part.split("\n", 1)
        words = name.split()
        gap = words[0] == "gap"
        race = words[gap] != "right"
        yield name, None if race == gap else "E0208" if words[0] == "closure" else "E0379", turn_left_matrix.HEAD + text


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
            if codes == ({refused} if refused else set()) and bool(codes) == (p.returncode != 0):
                return None
            return "%s: %s\n%s" % (name, sorted(codes) or p.returncode, text[len(turn_left_matrix.HEAD):])
        all_of = list(programs())
        with concurrent.futures.ThreadPoolExecutor(3) as pool:
            bad = [b for b in pool.map(wrong, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    kinds = [name.split()[0] for name, _, _ in all_of]
    print("turn_between_matrix %s: %d races, %d closures, %d correct programs, %d gaps, %d wrong" % (
        "FAILED" if bad else "OK", kinds.count("race"), kinds.count("closure"), kinds.count("right"), kinds.count("gap"), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
