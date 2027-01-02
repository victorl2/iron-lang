#!/usr/bin/env python3
"""One turn of a parallel `for` writes a page in a block and another one only reads it, long loops
before the write, and handles of tasks before the loop (#4251).

Each program is checked with the borrow checker off: a race is refused (CODES), a
correct program is accepted.

READS x WRITES x LOCKS   turn 1 reads what turn 0 writes in a `copy` block, with the locks that
          each holds.
global    the page of a global, which is asked with the checker on and in strict mode too.
names     two names that `main` gives one page, or two locks, or not.
looks     turns that only read with the methods of a list or a map.
rounds()  a long inner loop that uses a lock, an atomic, or looks at a page under a lock, and
          then a copy that writes; and one whose last round makes it, which a closure, a
          `defer`, a Float, an enum or an optional leads to.
replaced  the block puts another list, map, object or enum in the place of one of which the
          other turn reads a part, or all.
not told  a method of a field that only looks, beside a copy of which it is not told when a
          turn makes it: refused, as any method of the field was.
TASKS     a handle that `main` puts into a field or takes out of a list: `n` is more than 1 in
          one order of the steps (race), or in none.

Usage: turn_reads_matrix.py IRONC [--jobs N] [--tsan]
  --tsan: the correct programs that only read and write are built and run under ThreadSanitizer.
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
enum Mode { Idle, Go }
object Page {
    var n: Int
    var k: Int
    var xs: [Int]
    var m: Map[Int, Int]
    init() {
        self.n = 0
        self.k = 0
        self.xs = [1, 2, 3]
        self.m = Map()
        self.m.put(1, 1)
    }
    readonly func number() -> Int { return self.n }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
object L {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.xs[1] = 5 }
}
func number_of(p: shared Page) -> Int { return p.n }
'''
CODES = {"E0208", "E0379", "E0380"}
PROGRAMS = {}       # (name, do two turns race?): (the program, the modes)
SAFE = []           # names of correct programs that run to their end and that --tsan runs


def program(race, name, text, modes=("off",), runs=False):
    assert (name, race) not in PROGRAMS, name
    PROGRAMS[name, race] = (HEAD + text, modes)
    if runs and not race:
        SAFE.append(name)


# ── One writes, one reads ───────────────────────────────────────────────────

WRITES = {      # what a turn does: the place that it writes
    "a copy": ("val c = b", "n"),
    "a copy of a list": ("val c = bl.copy()", "n"),
    "a list element": ("val c = l", "xs"),
}
READS = {       # and the place that another one reads
    "a field": ('println("{b.p.n}")', "n"),
    "a method": ("val x = b.p.number()", "n"),
    "a call": ("val x = number_of(b.p)", "n"),
    "a condition": ("if b.p.n > 2 { println(\"more\") }", "n"),
    "the other field": ("val x = b.p.k", "k"),
    "the element": ("val x = b.p.xs[1]", "xs"),
    "another element": ("val x = b.p.xs[0]", "xs 0"),
    "the length": ("val x = b.p.xs.len()", "len"),
    "the sum": ("val x = b.p.xs.sum()", "xs"),
    "every element": ("for x in b.p.xs { if x > 7 { println(\"more\") } }", "xs"),
    "a copy of the list": ("val x = b.p.xs.copy()", "xs"),
}
LOCKS = {       # (around the write, around the read, do they keep the two apart?)
    "no lock": ("", "", False),
    "the writer's lock": ("val g = m.lock()", "", False),
    "the reader's lock": ("", "val g = m.lock()", False),
    "one lock": ("val g = m.lock()", "val g = m.lock()", True),
}
WORK = '''func work(b: W, bl: [W], l: L, m: Mutex[Int]) {
    for i in range(2) parallel {
        if i == 0 {
            %s
            %s
        }
        if i == 1 {
            %s
            %s
        }
    }
}
func main() {
    val p = shared Page()
    work(W(p), [W(p)], L(p), Mutex(0))
}
'''
for wn, (w, to) in WRITES.items():
    for rn, (rd, of) in READS.items():
        for ln, (wl, rl, apart) in LOCKS.items():
            program(to == of and not apart, "%s, %s, %s" % (wn, rn, ln),
                    WORK % (wl, w, rl, rd.replace("b.p", "l.p") if to == "xs" else rd), runs=True)
program(False, "one turn reads what it wrote", '''func work(b: W) {
    for i in range(3) parallel {
        if i == 0 {
            val c = b
            println("{b.p.n}")
        }
    }
}
func main() { work(W(shared Page())) }
''', runs=True)
program(True, "every turn reads and one writes", '''func work(b: W) {
    for i in range(3) parallel {
        if i == 0 { val c = b }
        println("{b.p.n}")
    }
}
func main() { work(W(shared Page())) }
''')

for name, rd in (("the length", "p.xs.len()"), ("an element", "p.xs[0]"), ("the sum", "p.xs.sum()"), ("a copy", "p.xs.copy()")):
    for race in (True, False):      # (the lock is let go of before the read, or not)
        program(race, "every turn adds under a lock and one reads, " + name, '''object A {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.xs.push(1) }
}
func work(b: A, p: shared Page, m: Mutex[Int]) {
    for i in range(2) parallel {
        {
            val g = m.lock()
            val c = b
            %s
        }
        %s
    }
}
func main() {
    val p = shared Page()
    work(A(p), p, Mutex(0))
}
''' % (("", "if i == 1 { val x = %s }" % rd) if race else ("if i == 1 { val x = %s }" % rd, "")), runs=True)

# ── A whole value is replaced ───────────────────────────────────────────────

PARTS = {       # the field: (its type, its first value, what the block puts there, what is read of it)
    "a list": ("[Int]", "[1, 2, 3]", "[7, 8]", ("b.p.v.len()", "b.p.v[0]", "b.p.v.sum()")),
    "a map": ("Map[Int, Int]", "Map()", "Map()", ("b.p.v.len()", "b.p.v.has(1)")),
    "a list of lists": ("[[Int]]", "[[1], [2]]", "[[3], [4]]", ("b.p.v[0].len()", "b.p.v[1][0]")),
    "an object": ("In", "In(1)", "In(4)", ("b.p.v.n", "b.p.v.xs[0]")),
    "a fixed array": ("[Int; 3]", "[1, 2, 3]", "[3, 3, 3]", ("b.p.v[1]",)),
    "an enum": ("Mode", "Mode.Idle", "Mode.Go", ("b.p.v == Mode.Go",)),
    "an optional": ("Int?", "null", "4", ("b.p.v == null",)),
}
for name, (kind, first, new, reads) in PARTS.items():
    for rd in reads:
        for race in (True, False):
            program(race, "%s is replaced, %s" % (name, rd), '''object In {
    var n: Int
    var xs: [Int]
    init(n: Int) {
        self.n = n
        self.xs = [n]
    }
}
object Q {
    var v: %s
    var w: %s
    init() {
        self.v = %s
        self.w = %s
    }
}
object R {
    val p: shared Q
    init(p: shared Q) { self.p = p }
    copy { self.p.%s = %s }
}
func work(b: R) {
    for i in range(3) parallel {
        if i == 0 { val c = b }
        if i == 1 { val x = %s }
    }
}
func main() { work(R(shared Q())) }
''' % (kind, kind, first, first, "v" if race else "w", new, rd), runs=True)

# ── It is not told which turn makes the copy ────────────────────────────────

for name, before, when in (("a sine", "", "Math.sin(Float(i)) < 2.0"), ("a string", "", '"{i}abc".contains("abc")'),
                           ("a long loop", "var t = 0\n        for k in range(300000) { t = (t * 7 + b.p.k) %% 1000003 }", "t >= 0")):
    program(True, "%s before a copy, and the length" % name, '''import math
func work(b: W) {
    for i in range(3) parallel {
        %s
        if %s { val c = b }
        println("{b.p.xs.len()}")
    }
}
func main() { work(W(shared Page())) }
''' % (before.replace("%%", "%"), when))

# Turn 1 makes the copy only while turn 0 is between two steps, so no two of the three meet when
# these run alone. (The first copy makes a list longer, which is not followed in every order.)
for name, when in (("equal", "f.get() == 1"), ("more", "f.get() > 0")):
    program(True, "a third turn lets another one copy, " + name, '''object A {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.xs.push(1) }
}
func work(y: A, b: A, f: AtomicInt) {
    for i in range(3) parallel {
        if i == 0 {
            val c = y
            val a0 = f.add(1)
            val a1 = f.add(-1)
        }
        if i == 1 {
            if %s { val c = b }
        }
        if i == 2 { println("{b.p.xs.len()}") }
    }
}
func main() { work(A(shared Page()), A(shared Page()), AtomicInt.new(0)) }
''' % when)

# ── What only the copy itself would lead to ─────────────────────────────────

for count in (1, 60, 300000):
    program(False, "the copy would make its own number, %d rounds" % count, '''func work(b: W, m: Mutex[Int]) {
    for i in range(3) parallel {
        for k in range(%d) {
            var z = 0
            {
                val h = m.lock()
                z = b.p.n
            }
            if z > 0 and k == %d { val c = b }
        }
    }
}
func main() { work(W(shared Page()), Mutex(1)) }
''' % (count, count - 1), runs=True)
for count in (100, 1000, 200000):
    for two in (False, True):
        program(False, "set and then added to, %d rounds%s" % (count, ", two names" if two else ""), '''func work(b: W, f: AtomicInt, g: AtomicInt) {
    for i in range(3) parallel {
        for k in range(%d) {
            f.set(0)
            val z = %s.add(1)
        }
        if f.get() > 100 { val c = b }
    }
}
func main() {
    val f = AtomicInt.new(0)
    work(W(shared Page()), f, f)
}
''' % (count, "g" if two else "f"), runs=True)

# Two turns write, which only some values of the clock and some orders lead to. What is asked about
# the reads may not take the steps that this needs.
# The program stands whole: with the objects above fewer questions are asked, and nothing is lost.
PROGRAMS["a write that takes many questions", True] = ('''import time
import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } }
}
func work(on: AtomicInt, m: Mutex[Int], b: W) {
    for i in range(6) parallel {
        if i == 1 {
            {
                val g1 = m.lock()
                val v2 = g1.get()
                if v2 > 2 {
                    { val c3 = b }
                    { val c4 = b }
                }
            }
        }
        if i < 2 {
            var v6 = 0
            {
                val g5 = m.lock()
                v6 = g5.get()
                g5.set(g5.get() + 1)
            }
            if v6 < 2 {
                var v8 = 0
                {
                    val g7 = m.lock()
                    v8 = g7.get()
                }
                if v8 >= 1 {
                    {
                        val g9 = m.lock()
                        val v10 = g9.get()
                        g9.set(2)
                        if v10 != 3 {
                            { val c11 = b }
                            { val c12 = b }
                        }
                    }
                    { val c13 = b }
                }
                {
                    val g14 = m.lock()
                    val v15 = g14.get()
                    if v15 > 1 {
                        if on.compare_and_set(2, 2) {
                            { val c16 = b }
                        }
                        { val c17 = b }
                    }
                }
            }
            val v18 = on.add(1)
            if v18 > 2 {
                var v20 = 0
                {
                    val g19 = m.lock()
                    v20 = g19.get()
                }
                if v20 < 0 {
                    { val c21 = b }
                }
            }
        }
    }
}
func main() {
    val on = AtomicInt.new(0)
    val m = Mutex(Time.now_ms() % 3)
    val b = W(shared Page())
    work(on, m, b)
    work(on, m, b)
}
''', ("off",))

# ── A global, in every mode ─────────────────────────────────────────────────

ALL = ("off", "on", "strict")
for race, name, rd in ((True, "the page of a global", 'println("{G.p.n}")'), (False, "another field of a global", 'println("{G.p.k}")')):
    program(race, name, '''val G = W(shared Page())
func work() {
    for i in range(2) parallel {
        if i == 0 { val c = G }
        if i == 1 { %s }
    }
}
func main() { work() }
''' % rd, ALL, True)

# ── Two names, two locks ────────────────────────────────────────────────────

NAMES = '''func work(a: W, b: W) {
    for i in range(2) parallel {
        if i == 0 { val c = a }
        if i == 1 { %s }
    }
}
func main() {
    val p = shared Page()
    work(W(p), W(%s))
}
'''
TWO_LOCKS = '''func work(a: W, m: shared Mutex[Int], l: shared Mutex[Int]) {
    for i in range(2) parallel {
        if i == 0 {
            val g = m.lock()
            val c = a
        }
        if i == 1 {
            val g = l.lock()
            %s
        }
    }
}
func main() {
    val m = shared Mutex(0)
    work(W(shared Page()), m, %s)
}
'''
for what, one in (("written", "val c = b"), ("read", 'println("{b.p.n}")')):
    program(True, "two names of one page, " + what, NAMES % (one, "p"))
    program(False, "two names of two pages, " + what, NAMES % (one, "shared Page()"), runs=True)
for what, one in (("written", "val c = a"), ("read", 'println("{a.p.n}")')):
    program(True, "two locks, " + what, TWO_LOCKS % (one, "shared Mutex(0)"))
    program(False, "two names of one lock, " + what, TWO_LOCKS % (one, "m"), runs=True)

# ── Built-in methods that only look ─────────────────────────────────────────

LOOKS = {"len": "b.p.xs.len()", "sum": "b.p.xs.sum()", "contains": "b.p.xs.contains(9)", "map len": "b.p.m.len()",
         "map has": "b.p.m.has(1)", "list copy": "b.p.xs.copy()"}
for name, e in LOOKS.items():
    program(False, "only looks, " + name, '''object H {
    val p: shared Page
    init(p: shared Page) { self.p = p }
}
func work(b: H) {
    for i in range(3) parallel { val x = %s }
}
func main() { work(H(shared Page())) }
''' % e, runs=True)
for name, e in (("push", "b.p.xs.push(1)"), ("put", "b.p.m.put(1, 2)"), ("set", "b.p.xs.set(0, 2)")):
    program(True, "changes, " + name, '''object H {
    val p: shared Page
    init(p: shared Page) { self.p = p }
}
func work(b: H) {
    for i in range(3) parallel { %s }
}
func main() { work(H(shared Page())) }
''' % e)

# ── Long loops ──────────────────────────────────────────────────────────────

SYNC = {
    "set to one number": "m.lock().set(0)",
    "set to the round": "m.lock().set(k)",
    "added": "val z = f.add(1)",
    "asked": "val z = f.get()",
    "set and added": "m.lock().set(k)\n            val z = f.add(2)",
}


def rounds():
    for count in (3, 100, 200, 1000, 200000):
        for name, body in SYNC.items():
            text = '''func work(b: W, f: AtomicInt, m: Mutex[Int]) {
    for i in range(3) parallel {
        for k in range(%d) {
            %s
        }
        %s
        val c = b
    }
}
func main() { work(W(shared Page()), AtomicInt.new(0), Mutex(1)) }
'''
            program(True, "%s, %d rounds" % (name, count), text % (count, body, ""))
            program(False, "%s, %d rounds" % (name, count), text % (count, body, "val g = m.lock()"))
        for more in (0, 1):     # the page has 1 at the most
            program(more == 0, "the last round looks, %d rounds" % count, '''func main() {
    val b = W(shared Page())
    val s = W(shared Page())
    val m = Mutex(1)
    for i in range(3) parallel {
        if i == 2 {
            val h = m.lock()
            val c = s
        }
        for k in range(%d) {
            var z = 0
            {
                val h = m.lock()
                z = s.p.n
            }
            if z > %d and k == %d { val c = b }
        }
    }
}
''' % (count, more, count - 1))
    for count in (60, 1000, 10000):
        for name, before, body in (
                ("a closure", "val hit = func(k: Int) -> Bool { return k == %d }", "if hit(k) { val c = b }"),
                ("a defer", "var x = 0", "defer { x += 1 }\n            if x == %d { val c = b }"),
                ("a Float", "var x = 0.0", "x += 1.0\n            if x == %d.0 { val c = b }"),
                ("an enum", "var o = Mode.Idle", "match o {\n                Mode.Idle -> { }\n                Mode.Go -> { val c = b }\n            }\n            if k == %d { o = Mode.Go }"),
                ("an optional", "var o: Int? = null", "if o != null { val c = b }\n            if k == %d { o = 1 }")):
            for race in (True, False):
                at = count - 2 if race else count + 5
                program(race, "%s leads to it, %d rounds" % (name, count), '''func main() {
    val b = W(shared Page())
    for i in range(3) parallel {
        %s
        for k in range(%d) {
            %s
        }
    }
}
''' % (before % at if "%d" in before else before, count, body % at if "%d" in body else body))


rounds()

# ── Handles of tasks ────────────────────────────────────────────────────────

TASK = '''val %s = spawn("t") {
        val x = f.add(1)
        return x
    }
    '''
LIST = TASK % "a" + TASK % "b" + "var l: [Task[Int]] = []\n    l.push(a.take())\n    l.push(b.take())\n    "
FIELD = "var j = J()\n    " + TASK % "a" + "j.h = a.take()\n    "
DEEP = "var j = JJ()\n    " + TASK % "a" + "j.j.h = a.take()\n    "
BLOCK = TASK % "a" + "if n == 0 {\n        var j = J()\n        j.h = a.take()\n    }\n    "
TASKS = {       # what `main` does: (what `f` may have then, what it never has)
    "one is popped": (LIST + "val q = await l.pop()", "f.get() == 1", "f.get() == 0"),
    "the first is removed": (LIST + "val q = await l.remove(0)", "f.get() == 1", "f.get() == 0"),
    "one is popped and named": (LIST + "val q = l.pop()", "f.get() == 0", "f.get() == 3"),
    "both are popped": (LIST + "val q = await l.pop()\n    val p = await l.pop()", "q == 1", "f.get() != 2"),
    "one is popped and ends": (LIST + "l.pop()", "f.get() == 1", "f.get() == 0"),
    "in a field": (FIELD, "f.get() == 0", "f.get() == 2"),
    "in a field of a field": (DEEP, "f.get() == 0", "f.get() == 2"),
    "a field gets another one": (FIELD + TASK % "b" + "j.h = b.take()", "f.get() == 1", "f.get() == 0"),
    "the object of the field ended": (BLOCK, "f.get() == 1", "f.get() == 0"),
    "the object moved to a block": (FIELD + "if n == 0 { val k = j.take() }", "f.get() == 1", "f.get() == 0"),
    "the object is replaced": (FIELD + "j = J()", "f.get() == 1", "f.get() == 0"),
}
for name, (before, may, never) in TASKS.items():
    for race, asks in ((True, may), (False, never)):
        program(race, name, '''object J {
    var h: Task[Int]?
    init() { self.h = null }
}
object JJ {
    var j: J
    init() { self.j = J() }
}
func work(on: AtomicInt, b: W, n: Int) {
    for i in range(4) parallel {
        if n > i { val c = b }
        val z = on.add(1)
    }
}
func main() {
    val f = AtomicInt.new(0)
    var n = 0
    %s
    if %s { n = 2 }
    work(AtomicInt.new(0), W(shared Page()), n)
}
''' % (before, asks))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--tsan", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)

    def one(number, name, race, text, modes, folder):
        path = os.path.join(folder, "%d.iron" % number)
        with open(path, "w") as f:
            f.write(text)
        for mode in modes:
            p = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if bool(codes) != race or codes - CODES or (p.returncode != 0) != race:
                return "%s, %s, %s: %s\n%s" % (name, "race" if race else "right", mode, " ".join(sorted(codes)) or "accepted", text)
        if a.tsan and not race and name in SAFE:
            out = path[:-5]
            env = dict(os.environ, IRON_CFLAGS="-fsanitize=thread -g -O1")
            b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", out], capture_output=True, text=True, env=env, timeout=300)
            r = subprocess.run([out], capture_output=True, text=True, timeout=300) if b.returncode == 0 else b
            if r.returncode or "ThreadSanitizer" in r.stderr:
                return "%s: under ThreadSanitizer\n%s\n%s" % (name, r.stderr[-2000:], text)
        return None

    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        wrong = [w for w in ex.map(lambda x: one(x[0], *x[1][0], *x[1][1], folder), enumerate(PROGRAMS.items())) if w]
    for w in wrong:
        print(w)
    print("turn_reads_matrix %s: %d races, %d correct programs, %d wrong"
          % ("FAILED" if wrong else "OK", sum(r for _, r in PROGRAMS), sum(not r for _, r in PROGRAMS), len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
