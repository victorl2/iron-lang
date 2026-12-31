#!/usr/bin/env python3
"""What is there when the turns of a parallel `for` start (#4187).

`var most = n * 2`, `most += 1`, and `if most > i { val c = b }` in the loop: what the
turns ask about was changed before the loop, was given by a function, or lies in a
list that the function filled. Which numbers it can be is said by the way to the
loop, from the start of the function, or of `main`. Each loop is checked with the
borrow checker off, with each block of BLOCKS, as

    race       two turns can come to the copy: refused with E0379
    right      no two can: accepted

BEFORE has numbers that `work` makes of its parameter `n`, which `main` gives from
CLOCK. ELEMENTS has what `main` puts into a list, and how often it calls `work`. In
WHOLE are programs in which something else decides. GAPS are races that are
accepted, and correct loops that are refused. Take a line off with the fix.

Usage: turn_before_loop_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import time
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %s
}
object Item {
    val id: Int
    init(id: Int) { self.id = id }
}
func limit() -> Int { return Time.now_ms() %% 4 + 2 }
func three() -> Int { return 3 }
func one() -> Int { return 1 }
func less(n: Int) -> Int { return n - 1 }
func few(n: Int) -> Int {
    if n > 3 { return 1 }
    return 0
}
'''
BLOCKS = {
    "copy": "copy { self.p.n += 1 }",
    "copy long": "copy { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } }",
    "copy asks": "copy { if self.p.n >= 0 { self.p.n += 1 } }",
    "drop": "drop { self.p.n += 1 }",
}

# Before the loop; what the turn `i` of eight asks; can it be so for two of them?
BEFORE = [
    ("var most = n * 2; most += 1", "most > i", True), ("var most = n * 2; most += 1", "most == i", False),
    ("var most = n; most = most % 2", "most > i", False), ("var most = n; most = most % 3", "most > i", True),
    ("var most = 0; if n > 3 { most = 5 }", "most > i", True), ("var most = 0; if n > 3 { most = 1 }", "most > i", False),
    ("var most = n; if most > 1 { most = 1 }", "most > i", False), ("var most = n; if most > 2 { most = 2 }", "most > i", True),
    ("var most = n * 2; most += 1; if most > 1 { return }", "most > i", False), ("var most = n * 2; most += 1; if most > 3 { return }", "most > i", True),
    ("var most = 0; for q in range(3) { most += n }", "most > i", True), ("var most = 0; for q in range(3) { most += n }", "most == i", False),
    ("var most = 0; while most < n { most += 1 }", "most > i", True),
    ("var most = 0; for x in m { if x > most { most = x } }", "most > i", True), ("var most = 0; for x in m { if x > most { most = 1 } }", "most > i", False),
    ("val most = limit()", "most > i", True), ("val most = limit()", "most == i", False),
    ("val most = three()", "most > i", True), ("val most = one()", "most > i", False),
    ("val most = less(n)", "most > i", True), ("val most = few(n)", "most > i", False), ("val most = few(n) + 1", "most > i", True),
    ("var on = false; if n > 3 { on = true }", "on", True), ("var on = false; if n > 30 { on = true }", "on", False),
    ("var on = n > 3; on = not on", "on", True),
    ("var on = false; var off = true; if n > 3 { on = true; off = false }", "(i == 0 and on) or (i == 1 and off)", False),
    ("var on = false; var off = false; if n > 3 { on = true; off = true }", "(i == 0 and on) or (i == 1 and off)", True),
    ("var l: [Int] = []; for q in range(8) { l.push(q % (n + 1)) }", "l[i] == 1", True),
    ("var l: [Int] = []; for q in range(8) { l.push(q + n) }", "l[i] == 9", False),
    ("var l: [Int] = []; for q in range(8) { l.push(n) }", "l[i] == 1", True),
    ("var l: [Int] = []; for q in range(8) { l.push(q) }; l[4] = 1", "l[i] == 1", True),
    ("var l: [Int] = []; for q in range(n + 8) { l.push(q) }", "l[i] == 1", False),
]
BEFORE_LOOP = '''func work(m: [Int], n: Int, b: W) {
%s    for i in range(8) parallel {
        if %s { val c = b }
    }
}
func main() {
    val m = [Time.now_ms() %% 9, Time.now_ms() %% 9]
    work(m, Time.now_ms() %% 11, W(shared Page()))
}
'''

# What `main` does with the list `m`, whose elements the turns ask whether they are 1.
CLOCK = "Time.now_ms() % 9"
ELEMENTS = [
    ("for q in range(%s) { m.push(Item(q)) }; work(m, b)" % CLOCK, False), ("for q in range(%s) { m.push(Item(q / 2)) }; work(m, b)" % CLOCK, True),
    ("for q in range(%s + 6) { m.push(Item(q %% 4)) }; work(m, b)" % CLOCK, True),
    ("for q in range(%s) { val id = q * 2 + 1; m.push(Item(id)) }; work(m, b)" % CLOCK, False),
    ("for q in range(8) { m.push(Item(q)) }; if %s > 4 { println(\"late\") }; work(m, b)" % CLOCK, False),
    ("for q in range(8) { m.push(Item(q)) }; if %s > 4 { m.push(Item(1)) }; work(m, b)" % CLOCK, True),
    ("for q in range(8) { m.push(Item(q)) }; work(m, b); work(m, b)", False),
    ("for q in range(8) { m.push(Item(q)) }; work(m, b); m.push(Item(1)); work(m, b)", True),
    ("for q in range(8) { m.push(Item(q)) }; work(m, b); work([Item(1), Item(1)], b)", True),
    ("for q in range(8) { m.push(Item(q)) }; for k in range(3) { work(m, b) }", False),
    ("for k in range(3) { m.push(Item(1)); work(m, b) }", True),
    ("for q in range(200) { m.push(Item(q)) }; work(m, b)", False), ("for q in range(200) { m.push(Item(q % 100)) }; work(m, b)", True),
    ("for q in range(Time.now_ms() % 400) { m.push(Item(q % 100)) }; work(m, b)", True),
    ("for q in range(8) { m.push(Item(q)) }; m[4] = Item(1); work(m, b)", True), ("for q in range(8) { m.push(Item(q)) }; m.insert(0, Item(1)); work(m, b)", True),
    ("for q in range(Time.now_ms() % 400) { m.push(Item(q)) }; work(m, b)", False),
]
ELEMENTS_LOOP = '''func work(m: [Item], b: W) {
    for x in m parallel {
        if x.id == 1 { val c = b }
    }
}
%sfunc main() {
    val b = W(shared Page())
    var m: [Item] = []
%s}
'''
DEAD = "func dead(m: [Item], b: W) { work(m, b) }\n"

MOST = "    for i in range(8) parallel {\n        if %s { val c = b }\n    }\n"
CELL = "object Cell {\n    var k: Int\n    init() { self.k = 1 }\n}\n"
# More answers than there are ways that are followed: what comes before is passed over.
NOISE = "func noise() {\n    var s = 0\n" + "".join("    if Time.now_ms() %% %d == 1 { s += %d }\n" % (k + 2, k) for k in range(12)) + "    println(\"{s}\")\n}\n"
K = "func work(k: Int, b: W) {\n" + MOST % "k > i" + "}\n"
WHOLE = {
    "a global after a call that is passed over": (NOISE + K + "var G: Int = 1\nfunc bump() { G = 5 }\nfunc main() {\n    noise()\n    bump()\n    work(G, W(shared Page()))\n}\n", True),
    "a global in a call that is passed over": (NOISE + K + "var G: [Int] = [1]\nfunc bump() {\n    noise()\n    G[0] = 5\n}\nfunc main() {\n    bump()\n    work(G[0], W(shared Page()))\n}\n", True),
    "a slice from where the clock says": (K + "func main() {\n    var out = [1, 1, 1]\n    val v = out.view_mut().slice(Time.now_ms() % 2, 3)\n    for i in range(2) parallel { v[i] = 5 }\n    work(out[1], W(shared Page()))\n}\n", True),
    "a slice for a call that is passed over": (NOISE + K + "func refill(v: ViewMut[Int]) {\n    noise()\n    v[0] = 5\n}\nfunc main() {\n    var out = [1, 1, 1]\n    val v = out.view_mut().slice(1, 2)\n    refill(v)\n    work(out[1], W(shared Page()))\n}\n", True),
    "a call that is passed over": (NOISE + K + "func main() {\n    val k = 1\n    noise()\n    work(k, W(shared Page()))\n}\n", False),
    "out of a lock that main has": ("func work(n: Int, b: W) {\n    var q = 1\n    if n == 3 { q = 5 }\n" + MOST % "q > i" + "}\nfunc main() {\n    val m = Mutex(1)\n    work(m.lock().get(), W(shared Page()))\n}\n", False),
    # The turns of another loop ran in one order, and may run in another one.
    "an order of turns": ("func work(k: Int, b: W) {\n" + MOST % "k > i" + "}\nfunc main() {\n    val last = Mutex(0)\n    for i in range(2) parallel {\n"
                          "        if i == 0 { last.lock().set(5) } else { last.lock().set(1) }\n    }\n    work(last.lock().get(), W(shared Page()))\n}\n", True),
    "a lambda": ("func work(b: W) {\n    val f = func(k: Int) -> Void {\n" + MOST % "k > i" + "    }\n    f(1)\n    f(4)\n}\nfunc main() { work(W(shared Page())) }\n", True),
    "a clock that says much": ("func work(k: Int, b: W) {\n" + MOST % "k > 900000000000000" + "}\nfunc main() { work(Time.now_ns(), W(shared Page())) }\n", True),
    "a drop block that calls": ("func work(k: Int, b: W) {\n" + MOST % "k > i" + "}\nobject D {\n    val k: Int\n    val b: W\n    init(k: Int, b: W) {\n        self.k = k\n        self.b = b\n    }\n"
                                "    drop { work(self.k, self.b) }\n}\nfunc main() {\n    val b = W(shared Page())\n    val d = D(5, b)\n    work(1, b)\n}\n", True),
    "another name": (CELL + "func bump(var x: shared Cell) { x.k = 6 }\nfunc work(x: shared Cell, var y: shared Cell, b: W) {\n    val was = x.k\n    bump(y)\n    val most = x.k\n" + MOST % "most > i" +
                     "}\nfunc main() {\n    val x = shared Cell()\n    var y = x\n    work(x, y, W(shared Page()))\n}\n", True),
    "between two calls": (CELL + "func work(x: shared Cell, b: W) {\n" + MOST % "x.k > i" + "}\nfunc main() {\n    var x = shared Cell()\n    val b = W(shared Page())\n    work(x, b)\n    x.k = 5\n    work(x, b)\n}\n", True),
    "never called": ("func work(k: Int, b: W) {\n" + MOST % "k > i" + "}\nfunc main() {}\n", True),
    # The loop is in another one, or in a function that calls itself.
    "around it, once": ("func work(n: Int, b: W) {\n    var on = 0\n    for k in range(n) {\n" + MOST % "on == 1" + "        on = 1\n    }\n}\nfunc main() { work(1, W(shared Page())) }\n", False),
    "around it, twice": ("func work(n: Int, b: W) {\n    var on = 0\n    for k in range(n) {\n" + MOST % "on == 1" + "        on = 1\n    }\n}\nfunc main() { work(2, W(shared Page())) }\n", True),
    "around it, by the clock": ("func work(n: Int, b: W) {\n    var on = 0\n    for k in range(n) {\n" + MOST % "on > 5" + "        on += 1\n    }\n}\nfunc main() { work(Time.now_ms() % 9, W(shared Page())) }\n", True),
    "an element that the turns write": ("func work(b: W) {\n    var on = [0, 0, 0, 0, 0, 0, 0, 0]\n    for k in range(2) {\n        val first = on[0]\n" + MOST % "first == 1" +
                                        "        for i in range(8) parallel { on[i] = 1 }\n    }\n}\nfunc main() { work(W(shared Page())) }\n", True),
    "calls itself": ("func work(n: Int, b: W) {\n    if n > 0 {\n        work(n - 1, b)\n        return\n    }\n" + MOST % "n == i" + "}\nfunc main() { work(Time.now_ms() % 9, W(shared Page())) }\n", False),
    "calls itself, all": ("func work(n: Int, b: W) {\n    if n > 0 {\n        work(n - 1, b)\n        return\n    }\n" + MOST % "n == 0" + "}\nfunc main() { work(6, W(shared Page())) }\n", True),
    # Before `main`.
    "a global is made with it": ("func work(k: Int, b: W) -> Int {\n" + MOST % "k > i" + "    return k\n}\nval G: Int = work(5, W(shared Page()))\nfunc main() { println(\"{G} {work(1, W(shared Page()))}\") }\n", True),
    # What a global has, and what a `var` parameter leaves.
    "a global between two calls": ("var G: Int = 0\nfunc work(b: W) {\n" + MOST % "G > i" + "}\nfunc bump() { G += %d }\nfunc main() {\n    val b = W(shared Page())\n    work(b)\n    bump()\n    work(b)\n}\n" % 2, True),
    "a global between two calls, one": ("var G: Int = 0\nfunc work(b: W) {\n" + MOST % "G > i" + "}\nfunc bump() { G += %d }\nfunc main() {\n    val b = W(shared Page())\n    work(b)\n    bump()\n    work(b)\n}\n" % 1, False),
    "a var parameter": (CELL.replace("Cell", "Pair") + "func work(var h: Pair, b: W) {\n" + MOST % "h.k > i" + "    h.k += 3\n}\nfunc main() {\n    val b = W(shared Page())\n    var h = Pair()\n    work(h, b)\n    work(h, b)\n}\n", True),
    "a var parameter, one": (CELL.replace("Cell", "Pair") + "func work(var h: Pair, b: W) {\n" + MOST % "h.k > i" + "    h.k = 1\n}\nfunc main() {\n    val b = W(shared Page())\n    var h = Pair()\n    work(h, b)\n    work(h, b)\n}\n", False),
    # Turns, tasks and calls on the way that change nothing of it.
    "other turns before": ("func work(n: Int, b: W) {\n    var q = n\n    if q < 3 { q += 1 }\n" + MOST % "q > i and n > 5" + "}\nfunc main() {\n    for i in range(4) parallel { val z = i * 2 }\n    work(1, W(shared Page()))\n}\n", False),
    "a task before": ("func hello() { println(\"x\") }\n" + "func work(n: Int, b: W) {\n    var q = n\n    if n > 3 { q = 3 }\n" + MOST % "q == i" + "}\nfunc main() {\n    val h = spawn(\"t\") { hello() }\n    await h\n    work(Time.now_ms() % 5, W(shared Page()))\n}\n", False),
    "many loops before": ("".join("func work%d(m: [Item], n: Int, b: W) {\n    var q = n\n    if n > %d { q = %d }\n    for x in m parallel {\n        if x.id == q { val c = b }\n    }\n}\n" % (k, k, k) for k in range(6)) +
                          "func main() {\n    val b = W(shared Page())\n    var m: [Item] = []\n    for i in range(Time.now_ms() % 40) { m.push(Item(i)) }\n" + "".join("    work%d(m, Time.now_ms() %% 5, b)\n" % k for k in range(6)) + "}\n", False),
    "a call before that a lambda is given": ("func apply(f: func(Int) -> Void, n: Int) {\n    for i in range(4) parallel { if n > 3 { println(\"\") } }\n    f(n)\n}\nfunc work(q: Int, b: W) {\n" + MOST % "q == 1" +
                                             "}\nfunc main() {\n    var x = 0\n    val f = func(n: Int) { x += 1 }\n    apply(f, Time.now_ms() % 5)\n    work(x, W(shared Page()))\n}\n", True),
    # What the turns of the first call left in a lock.
    "a number out of a lock": ("func work(k: Mutex[Int], b: W) {\n    val most = k.lock().get()\n    for i in range(8) parallel {\n        if i == 0 { k.lock().set(5) }\n        if most > i { val c = b }\n    }\n}\n"
                               "func main() {\n    val k = Mutex(1)\n    val b = W(shared Page())\n    work(k, b)\n    work(k, b)\n}\n", True),
    "an atomic": ("import atomic\nfunc work(on: AtomicInt, b: W) {\n    if on.get() == 1 { return }\n    for i in range(8) parallel {\n        if i == 7 { on.set(1) }\n        if i < 4 and on.get() == 1 { val c = b }\n    }\n}\n"
                  "func main() { work(AtomicInt.new(0), W(shared Page())) }\n", True),
    "turns after many": ("func work(n: Int, b: W) {\n    for i in range(n) parallel {\n        if i >= 300 { val c = b }\n    }\n}\nfunc main() { work(Time.now_ms() % 2 + 350, W(shared Page())) }\n", True),
    "a sum of many clocks": ("func work(n: Int, b: W) {\n    var on = 0\n    for k in range(n) {\n" + MOST % "on == 1" + "        on = 1\n    }\n}\nfunc main() {\n    var s = 0\n    for i in range(300) { s += Time.now_ms() % 2 }\n    work(s, W(shared Page()))\n}\n", True),
    "a global of another": ("var G: Int = 0\nfunc work(b: W) {\n" + MOST % "G > i" + "}\nfunc bump() -> Int {\n    G += %d\n    return 1\n}\nval Z: Int = bump()\nfunc main() {\n    work(W(shared Page()))\n    println(\"{Z}\")\n}\n" % 2, True),
}
# #4187: a number that was read out of a lock or an atomic, more turns or more answers than are
# followed, what a global is declared with, and a list with more elements than turns are followed.
GAPS = {"a number out of a lock", "an atomic", "turns after many", "a global of another", "elements for q in range(Time.now_ms() % 400) { m.push(Item(q)) }; work(m, b)"}


def lines(text):
    """The statements, one on a line."""
    return "".join("    %s\n" % l.strip() for l in text.replace("{", "{\n").replace("}", "\n}\n").replace(";", "\n").split("\n") if l.strip())


def cases():
    for block in BLOCKS:
        head = HEAD % BLOCKS[block]
        for before, asks, race in BEFORE:
            yield "before %s, %s" % (before, asks), block, head + BEFORE_LOOP % (lines(before), asks), race
        for main, race in ELEMENTS:
            for dead in ("", DEAD):
                yield "elements " + main, block + (", never called too" if dead else ""), head + ELEMENTS_LOOP % (dead, lines(main)), race
        for name, (body, race) in WHOLE.items():
            yield name, block, head + body, race


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory() as tmp:
        def one(item):
            at, (name, block, source, race) = item
            path = os.path.join(tmp, "%d.iron" % at)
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
        all_of = list(cases())
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(one, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    print("turn_before_loop_matrix %s: %d loops, %d wrong" % ("FAILED" if bad else "OK", len(all_of), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
