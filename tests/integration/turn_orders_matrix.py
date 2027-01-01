#!/usr/bin/env python3
"""Orders of tasks before a parallel `for`, late rounds that a changing value leads to, and
loops in which a lock or an atomic keeps the turns apart (#4233).

Each program is checked with the borrow checker off: a race is refused with E0379, a
correct program is accepted.

TASKS     what `main` may find in an atomic or a lock while tasks of its own run, each of
          which waits for its own moment and may be interrupted between two steps: `n` is
          more than 1 in one order of the steps (race), or in none.
values()  a long inner loop changes a field, a `var` argument, a small integer or a sum, and
          one round of it, which is calculated, makes a copy that writes. Python runs the
          rounds and says whether two turns come to the copy.
reads()   turn 3 reads the page and turn 4 writes it, under the same lock or not.
asks()    each round of an inner loop asks an atomic or a lock for a value that it may have.
floats()  each turn compares a Float that `main` gives it.
GAPS      correct programs that are refused (#4306). Take a line off with the fix.

Usage: turn_orders_matrix.py IRONC [--jobs N]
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
    copy { self.p.n += 1 }
}
'''
WORK = '''func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
'''
END = "    work(AtomicInt.new(0), W(shared Page()), n)\n}\n"
PROGRAMS = {}       # (name, do two turns race?): the program


def program(race, name, text):
    assert (name, race) not in PROGRAMS
    PROGRAMS[name, race] = text


# name: (the race, the correct program): what `main` does before the loop
TASKS = {
    'two tasks': ('''    val f = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        val x = f.add(1)
        return 1
    }
    val h2 = spawn("b") {
        f.set(2)
        return f.get()
    }
    val q = await h2
    if q == 3 { n += 2 }
    val z = await h1
''', '''    val f = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        val x = f.add(1)
        return 1
    }
    val h2 = spawn("b") {
        f.set(2)
        return f.get()
    }
    val q = await h2
    if q == 1 { n += 2 }
    val z = await h1
'''),
    'two tasks with a question between': ('''    val f = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        val x = f.add(1)
        return 1
    }
    if f.get() == 0 { n += 1 }
    val h2 = spawn("b") {
        f.set(2)
        return f.get()
    }
    val q = await h2
    if f.get() == 3 { n += 2 }
    val z = await h1
''', '''    val f = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        val x = f.add(1)
        return 1
    }
    if f.get() == 0 { n += 1 }
    val h2 = spawn("b") {
        f.set(2)
        return f.get()
    }
    val q = await h2
    if f.get() == 4 { n += 2 }
    val z = await h1
'''),
    'interrupted': ('''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        f.set(2)
        return 1
    }
    if f.get() == 1 { n += 1 }
    if f.get() == 2 { n += 1 }
    val q = await h
''', '''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        f.set(2)
        return 1
    }
    if f.get() == 2 { n += 1 }
    if f.get() == 1 { n += 1 }
    val q = await h
'''),
    'lock let go between': ('''    val m = Mutex(0)
    var n = 0
    val h = spawn("a") {
        m.lock().set(1)
        m.lock().set(2)
        return 1
    }
    if m.lock().get() == 1 { n += 2 }
    val q = await h
''', '''    val m = Mutex(0)
    var n = 0
    val h = spawn("a") {
        val g = m.lock()
        g.set(1)
        g.set(2)
        return 1
    }
    if m.lock().get() == 1 { n += 2 }
    val q = await h
'''),
    'handle taken over': ('''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        return 1
    }
    var k = spawn("b") { return 0 }
    k = h.take()
    if f.get() == 0 { n += 1 }
    if f.get() == 1 { n += 1 }
    val q = await k
''', '''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        return 1
    }
    var k = spawn("b") { return 0 }
    val r = await h
    if f.get() == 0 { n += 1 }
    if f.get() == 1 { n += 1 }
    val q = await k
'''),
    'awaited before': ('''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        return 1
    }
    if f.get() == 0 { n += 2 }
    val q = await h
''', '''    val f = AtomicInt.new(0)
    var n = 0
    val h = spawn("a") {
        f.set(1)
        return 1
    }
    val q = await h
    if f.get() == 0 { n += 2 }
'''),
    'handle ends with its block': ('''    val f = AtomicInt.new(0)
    var n = 0
    {
        val h = spawn("a") {
            f.set(1)
            return 1
        }
        if f.get() == 0 { n += 2 }
    }
''', '''    val f = AtomicInt.new(0)
    var n = 0
    {
        val h = spawn("a") {
            f.set(1)
            return 1
        }
    }
    if f.get() == 0 { n += 2 }
'''),
    'one task sees another between': ('''    val f = AtomicInt.new(0)
    val g = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        f.set(1)
        g.set(1)
        return 1
    }
    val h2 = spawn("b") {
        val x = g.get()
        val y = f.get()
        return x * 10 + y
    }
    val q = await h2
    if q == 1 { n += 2 }
    val z = await h1
''', '''    val f = AtomicInt.new(0)
    val g = AtomicInt.new(0)
    var n = 0
    val h1 = spawn("a") {
        f.set(1)
        g.set(1)
        return 1
    }
    val h2 = spawn("b") {
        val x = g.get()
        val y = f.get()
        return x * 10 + y
    }
    val q = await h2
    if q == 10 { n += 2 }
    val z = await h1
'''),
    "var written under a lock": ('''    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var c = 0
    val h = spawn("a") {
        {
            val g = m.lock()
            c = 1
        }
        f.set(1)
        val z = f.add(0)
        return 0
    }
    {
        val g = m.lock()
        if f.get() == 0 and c == 1 { n += 2 }
    }
''', '''    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var c = 0
    val h = spawn("a") {
        {
            val g = m.lock()
            c = 1
        }
        f.set(1)
        val z = f.add(0)
        return 0
    }
    {
        val g = m.lock()
        if f.get() == 1 and c == 0 { n += 2 }
    }
'''),
    "var read under a lock": ('''    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var c = 0
    val h = spawn("a") {
        var v = 0
        {
            val g = m.lock()
            g.set(7)
            v = c
        }
        f.set(v)
        return 0
    }
    {
        val g = m.lock()
        c = 5
    }
    val q = await h
    if f.get() == 5 { n += 2 }
''', '''    val f = AtomicInt.new(0)
    val m = Mutex(0)
    var n = 0
    var c = 0
    val h = spawn("a") {
        var v = 0
        {
            val g = m.lock()
            g.set(7)
            v = c
        }
        f.set(v)
        return 0
    }
    {
        val g = m.lock()
        if g.get() == 7 { c = 5 }
    }
    val q = await h
    if f.get() == 5 { n += 2 }
'''),
}
for task_name, both in TASKS.items():
    for of_race, before in zip((True, False), both):
        program(of_race, task_name, HEAD + WORK + "func main() {\n" + before + END)

# A handle that a function returns in a list: the task runs on.
START = '''func start(f: AtomicInt) -> [Task[Int]] {
    var hs: [Task[Int]] = []
    val h = spawn("a") {
        f.set(1)
        return 1
    }
    %s
    return hs
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    val hs = start(f)
    if f.get() == 0 { n += 1 }
    if f.get() == 1 { n += 1 }
'''
program(True, "returned in a list", HEAD + WORK + START % "hs.push(h.take())" + END)
program(False, "returned in a list", HEAD + WORK + START % "val q = await h" + END)

# What `main` calculates with Float, and the clock.
for of_race, name, condition in (
        (False, "float same", "Float(1) != 1.0"), (True, "float same", "Float(1) == 1.0"),
        (False, "float less", "Float(1) > 1.5"), (True, "float less", "Float(1) < 1.5"),
        (False, "float half", "Float(3) / 2.0 != 1.5"), (True, "float half", "Float(3) / 2.0 == 1.5"),
        (False, "clock", "Time.now_ms() - Time.now_ms() > 0"), (True, "clock", "Time.now_ms() - Time.now_ms() < 0")):
    program(of_race, name, HEAD + WORK + "func main() {\n    var n = 0\n    if %s { n = 2 }\n" % condition + END)


# ---- values(): N rounds, and a round that the value chooses.

N = 50000
HELPERS = '''object O {
    var n: Int
    var s: Int8
    init() { self.n = 0
        self.s = 0 }
}
func setn(var o: O, v: Int) { o.n = v }
func setx(var x: Int, v: Int) { x = v }
'''


class Obj:
    def __init__(self):
        self.n = self.s = 0


def small(n):
    return (n + 128) % 256 - 128


# name: (the values, a round of Iron, when it copies, a generator that does the same in Python for turn `i`)
def _field(i, o):
    for k in range(N):
        o.n = k
        yield k, o.n == N - 3


def _added(i, o):
    for k in range(N):
        o.n += 2
        yield k, o.n == 2 * N - 4


def _small(i, o):
    for k in range(N):
        o.s = small(o.s + 1)
        yield k, k > N - 100 and o.s == 7


def _small_name(i, o):
    s = 0
    for k in range(N):
        s = small(s + 1)
        yield k, k > N - 100 and s == 7


def _two(i, o):
    x, y = 0, 1
    for k in range(N):
        x, y = y, (x + y) % 1000
        yield k, k > N - 5 and x == y


def _list(i, o):
    xs = [0, 0, 0]
    for k in range(N):
        xs[k % 3] = k
        yield k, k > N - 4 and xs[0] == N - 2


def _flag(i, o):
    f = False
    for k in range(N):
        f = f or k == N // 2
        yield k, f and k == N - 1


def _sum_if(i, o):
    x = 0
    for k in range(N):
        if k % 7 == 3:
            x += i + 1
        yield k, k == N - 1 and x > 2 * (N // 7)


def _break(i, o):
    for k in range(N):
        if k + 1 == N - 10:
            return
        yield k, k + 1 > N - 9


def _continue(i, o):
    x = 0
    for k in range(N):
        if k % 2:
            x += 1
            yield k, x == N // 2


VALUES = {
    "field": ("var o = O()", "o.n = k", "o.n == %d" % (N - 3), _field),
    "field of a handle": ("val o = shared O()", "o.n = k", "o.n == %d" % (N - 3), _field),
    "field of a callee": ("var o = O()", "setn(o, k)", "o.n == %d" % (N - 3), _field),
    "var argument": ("var x = 0", "setx(x, k)", "x == %d" % (N - 3), _field),
    "field added": ("var o = O()", "o.n += 2", "o.n == %d" % (2 * N - 4), _added),
    "small field": ("var o = O()", "o.s += 1", "k > %d and o.s == 7" % (N - 100), _small),
    "small name": ("var s: Int8 = 0", "s += 1", "k > %d and s == 7" % (N - 100), _small_name),
    "two names": ("var x = 0\n        var y = 1", "val t = x\n            x = y\n            y = (t + y) % 1000",
                  "k > %d and x == y" % (N - 5), _two),
    "element": ("var xs = [0, 0, 0]", "xs[k % 3] = k", "k > %d and xs[0] == %d" % (N - 4, N - 2), _list),
    "flag": ("var f = false", "if k == %d { f = true }" % (N // 2), "f and k == %d" % (N - 1), _flag),
    "sum of a branch": ("var x = 0", "if k % 7 == 3 { x += i + 1 }", "k == %d and x > %d" % (N - 1, 2 * (N // 7)), _sum_if),
    "break": ("var x = 0", "x += 1\n            if x == %d { break }" % (N - 10), "x > %d" % (N - 9), _break),
    "continue": ("var x = 0", "if k % 2 == 0 { continue }\n            x += 1", "x == %d" % (N // 2), _continue),
}


def values():
    for name, (names, steps, when, rounds) in VALUES.items():
        for loop in ("for", "while", "while not", "while true"):
            for turns in ("every turn", "turn 1"):
                copies = sum(any(now for _, now in rounds(i, Obj())) for i in range(4) if turns == "every turn" or i == 1)
                start = {"for": "        for k in range(%d) {\n" % N,
                         "while": "        var k = -1\n        while k < %d {\n            k += 1\n" % (N - 1),
                         "while not": "        var k = -1\n        while k != %d {\n            k += 1\n" % (N - 1),
                         "while true": "        var k = -1\n        while true {\n            k += 1\n            if k == %d { break }\n" % N}[loop]
                only = "" if turns == "every turn" else " and i == 1"
                program(copies > 1, "%s, %s, %s" % (name, loop, turns), HEAD + HELPERS + '''func work(b: W) {
    for i in range(4) parallel {
        %s
%s            %s
            if (%s)%s { val c = b }
        }
    }
}
func main() { work(W(shared Page())) }
''' % (names, start, steps, when, only))


# ---- reads(): the turns 0, 1 and 7 ask for what is never there, so the whole loop is looked at.

READS = '''object R {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { println("{self.p.n}") }
}
func work(on: AtomicInt, b: W, r: R, m: Mutex[Int], m2: Mutex[Int], w: RWLock[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            %s
        }
        if i == 4 {
            %s
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), R(p), Mutex(0), Mutex(0), RWLock(0))
}
'''


def reads():
    lock, other, write, read = "val g = m.lock()", "val g = m2.lock()", "val g = w.write()", "val g = w.read()"
    copy = "val c = b"
    for name, see in (("print", 'println("{b.p.n}")'), ("block that reads", "val c = r")):
        for race, how, one, two in (
                (False, "same lock", [lock, see], [lock, copy]),
                (True, "other lock", [lock, see], [other, copy]),
                (True, "reader has none", [see], [lock, copy]),
                (True, "writer has none", [lock, see], [copy]),
                (False, "read and write lock", [read, see], [write, copy]),
                (True, "two read locks", [read, see], [read, copy]),
                (True, "let go before", ["{ val g = m.lock() }", see], [lock, copy]),
                (False, "lock is written", [lock, see, "g.set(1)"], [lock, "g.set(2)", copy]),
                (True, "lock of one line", ["val x = m.lock().get()", see], [lock, copy]),
                (True, "other lock comes after", [lock, see, "{ val g3 = m2.lock() }"], [other, copy]),
                (False, "two locks", [lock, "val g3 = m2.lock()", see], [other, copy]),
                (False, "both read", [see], [see]),
                (False, "a value it never has", ["if on.get() == 5 { %s }" % see], [copy]),
                (True, "a value it has", ["if on.get() == 0 { %s }" % see], [copy])):
            program(race, "%s, %s" % (name, how), HEAD + READS % tuple("\n            ".join(s) for s in (one, two)))


# ---- asks(): `set` is what the turns do before the rounds.

def asks():
    for n in (3, 1000, 200000):
        for race, name, ask, start, before, after in (
                (False, "never set", "g.get() > 0", 0, "", ""),
                (True, "set before", "g.get() > 0", 1, "", ""),
                (True, "set by a turn", "g.get() > 0", 0, "if i == 3 { g.set(1) }", ""),
                (False, "set to the same", "g.get() > 0", 0, "if i == 3 { g.set(0) }", ""),
                (True, "set in a round", "g.get() > 0", 0, "", "if k == %d and i == 3 { g.set(1) }" % (n // 2)),
                (True, "added", "g.get() > 1", 0, "if i > 1 { val z = g.add(1) }", ""),
                (False, "added less", "g.get() > 2", 0, "if i > 1 { val z = g.add(1) }", ""),
                (False, "lock never set", "m.lock().get() > 0", 0, "", ""),
                (True, "lock set by a turn", "m.lock().get() > 0", 0, "if i == 3 { m.lock().set(1) }", "")):
            program(race, "%s, %d rounds" % (name, n), HEAD + '''func work(b: W, g: AtomicInt, m: Mutex[Int]) {
    for i in range(4) parallel {
        %s
        for k in range(%d) {
            if %s and k == %d { val c = b }
            %s
        }
    }
}
func main() { work(W(shared Page()), AtomicInt.new(%d), Mutex(0)) }
''' % (before, n, ask, n - 1, after, start))


# ---- floats(): each turn asks about `x`, which `main` says. One of these was 0.0, which had no name.

def floats():
    for race, kind, ask, given in (
            (False, "Int", "Float(x) == 2.5", "1"), (False, "Int", "Float(x) == 0.0", "1"), (True, "Int", "Float(x) == 0.0", "0"),
            (False, "Int", "Float(x) == 0.0 - 1.5", "1"), (False, "Float", "x == 0.0", "1.5"), (False, "Float", "x > 0.0", "0.0"),
            (True, "Float", "x > 0.0", "0.5"), (False, "Int", "Float(x) > 0.0", "0"), (True, "Int", "Float(x) > 0.0", "1"),
            (False, "Float", "x / 2.0 > 1.0", "1.5"), (True, "Float", "x / 2.0 > 1.0", "2.5"), (True, "Float", "x < 2.0", "Float(1) / 3.0"),
            (True, "Float32", "x > 0.0", "Float32(1.5)"), (True, "Float32", "x > Float32(0)", "Float32(1.5)"), (False, "Float32", "x < 0.0", "Float32(1.5)"),
            (True, "Float", "x > Float(0)", "1.0e300 * 10.0"), (True, "Float", "x < 0.0", "0.0 - Float(Float32(1.5))"), (True, "Float", "x > 0.3", "0.1 + 0.2"),
            (True, "Float", "1.0 / (x * Float(i * 0)) > 5.0", "1.0"), (True, "Float", "x * Float(i) > 1.0", "1.0"), (False, "Float", "x * Float(i) > 2.5", "1.0"),
            (False, "Int", "not (Float32(x) == 16777216.0)", "16777217"), (True, "Int", "Float(x) == 16777217.0", "16777217"),
            (True, "Float32", "Float32(i) + x >= x", "1.0"), (False, "Float32", "x / Float32(3) * Float32(3) > x", "1.0"),
            (False, "Float", "x + Float(i * 16777216) < 1.0", "0.0")):
        program(race, "%s with %s" % (ask, given), HEAD + '''func work(b: W, x: %s) {
    for i in range(4) parallel {
        if %s { val c = b }
    }
}
func main() { work(W(shared Page()), %s) }
''' % (kind, ask, given))


# The only turn that writes asks an atomic before it does, and another one only reads (or there is none).
def one_writes():
    for race, last in ((True, "val y = b"), (False, "val y = 1")):
        program(race, "one turn writes", HEAD + '''func work(b: W, c: W, f: AtomicInt, n: Int) {
    for i in range(3) parallel {
        if i == 0 {
            if f.add(1) == 7 { println("x") }
            val x = c
            %s
        }
        if i == 1 { if Float(n) > 0.5 { val z = c } }
        if i == 2 { println("{b.p.n}") }
    }
}
func main() { work(W(shared Page()), W(shared Page()), AtomicInt.new(0), 0) }
''' % last)


values()
reads()
asks()
floats()
one_writes()
GAPS = {"added less, 3 rounds", "added less, 1000 rounds", "added less, 200000 rounds"}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)

    def one(number, name, race, text, folder):
        path = os.path.join(folder, "%d.iron" % number)
        with open(path, "w") as f:
            f.write(text)
        p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        gap = name in GAPS and not race
        if codes == ({"E0379"} if race or gap else set()) and (p.returncode != 0) == bool(codes):
            return None
        return "%s, %s: %s\n%s" % (name, "race" if race else "right",
                                  "a gap that is closed" if gap and not codes else " ".join(sorted(codes)) or "accepted", text)

    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        wrong = [w for w in ex.map(lambda x: one(x[0], *x[1][0], x[1][1], folder), enumerate(PROGRAMS.items())) if w]
    for w in wrong:
        print(w)
    print("turn_orders_matrix %s: %d races, %d correct programs, %d wrong"
          % ("FAILED" if wrong else "OK", sum(r for _, r in PROGRAMS), sum(not r for _, r in PROGRAMS), len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
