#!/usr/bin/env python3
"""What a turn of a parallel `for` only reads, in a method, a lambda or a copy (#4263). The borrow
checker is off.

ALONE     no turn writes anything.
CALLS     the same calls where the lambda or the method writes, and where it does not.
LOCKED    a part of an object that a `copy` block writes under a lock, in one turn. Another turn
          reads it under that lock (the name says `locked`), or not.

GAPS are correct loops that are refused. Take a line off with the fix.

Usage: turn_only_reads_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

ALONE = '''import time
interface Sums { readonly func total() -> Int }
object Q impl Sums {
    var x: Int
    init() { self.x = 0 }
    readonly func sum() -> Int { return self.x }
    readonly func total() -> Int { return self.x }
    func bump() { self.x += 1 }
}
object Sheet {
    var q: Q
    var s: String
    var xs: [Int]
    var n: Int
    init() {
        self.q = Q()
        self.s = "a{Int(Time.now_ms())}"
        self.xs = [1, 2]
        self.n = 0
    }
    readonly func look() -> Int { return self.q.x }
}
func add(s: Sums) -> Int { return s.total() }
func run(p: shared Sheet, m: Mutex[Int]) {
    for i in range(4) parallel {
%s
    }
}
func main() { run(shared Sheet(), Mutex(0)) }
'''
ALONE_BODIES = {
    'method': 'val z = p.q.sum()',
    'copy': 'val z = p.q.copy()',
    'len': 'val z = p.s.len()',
    'map': 'val z = p.xs.map(func(k: Int) -> Int { return k + 1 })',
    'filter': 'val z = p.xs.filter(func(k: Int) -> Bool { return k > 1 })',
    'mapq': 'val z = [1].map(func(k: Int) -> Int { return p.q.x })',
    'mapn': 'val z = [1].map(func(k: Int) -> Int { return p.n })',
    'iface': 'val z = p.q.total()',
    'iface2': 'val z = add(p.q)',
    'own': 'val z = p.look()',
    'direct': 'val z = p.q.x',
    'lenxs': 'val z = p.xs.len()',
    'contains': 'val z = p.s.contains("a")',
    'lambda': 'val f = func() -> Int { return p.q.x }\nval z = f()',
    'reduce': 'val z = p.xs.reduce(0, func(a: Int, k: Int) -> Int { return a + k })',
    'each': 'p.xs.forEach(func(k: Int) { val z = k })',
    'copyxs': 'val z = p.xs.copy()',
    'dir copy': 'val z = p.copy()',
}
CALLS = '''object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
object X {
    var n: Int
    init() { self.n = 0 }
    func up() { self.n += 1 }
}
interface Does { readonly func go() -> Int }
object Bx impl Does {
    val h: shared X
    var k: Int
    init(h: shared X) {
        self.h = h
        self.k = 0
    }
    readonly func poke() -> Int {
        return bump(self.h)
    }
    readonly func go() -> Int {
        return bump(self.h)
    }
    readonly func look() -> Int { return self.h.n }
}
object Sheet {
    val box: Bx
    val x: shared X
    var n: Int
    var xs: [shared X]
    init(x: shared X) {
        self.box = Bx(x)
        self.x = x
        self.n = 0
        self.xs = [x]
    }
}
val KEEP: Mutex[Int] = Mutex(0)
func twice(f: func() -> Int) -> Int { return f() + f() }
func does(d: Does) -> Int { return d.go() }
func bump(x: shared X) -> Int {
    x.n += 1
    return x.n
}
func run(p: shared Sheet, q: shared X, w: W) {
    for i in range(4) parallel {
%s
    }
}
func main() {
    val x = shared X()
    run(shared Sheet(x), x, W(shared Page()))
}
'''
# (is it a race?)
CALLS_BODIES = {
    'poke': (True, 'val z = p.box.poke()'),
    'go': (True, 'val z = p.box.go()'),
    'does': (True, 'val z = does(p.box)'),
    'look': (False, 'val z = p.box.look()'),
    'look raced': (True, 'val z = p.box.look()\nif i == 0 { val y = p.box.poke() }'),
    'lam up': (True, 'val f = func() -> Int {\n    p.x.up()\n    return 1\n}\nval z = f()'),
    'lam bump': (True, 'val f = func() -> Int { return bump(p.x) }\nval z = f()'),
    'lam bump q': (True, 'val f = func() -> Int { return bump(q) }\nval z = f()'),
    'map bump': (True, 'val z = [1].map(func(k: Int) -> Int { return bump(p.x) })'),
    'map w': (True, 'val z = [1].map(func(k: Int) -> Int {\n    p.x.n += k\n    return k\n})'),
    'each w': (True, '[1].forEach(func(k: Int) { p.x.n += k })'),
    'each xs': (True, 'p.xs.forEach(func(x: shared X) { x.n += 1 })'),
    'map xs': (True, 'val z = p.xs.map(func(x: shared X) -> Int { return bump(x) })'),
    'map xs look': (False, 'val z = p.xs.map(func(x: shared X) -> Int { return x.n })'),
    'filter xs look': (False, 'val z = p.xs.filter(func(x: shared X) -> Bool { return x.n > 0 })'),
    'twice look': (False, 'val z = twice(func() -> Int { return p.x.n })'),
    'twice bump': (True, 'val z = twice(func() -> Int { return bump(p.x) })'),
    'twice poke': (True, 'val z = twice(func() -> Int { return p.box.poke() })'),
    'alias': (True, 'val s = p.x\nval f = func() -> Int { return bump(s) }\nval z = f()'),
    'alias w': (True, 'val s = p.x\nval f = func() -> Int {\n    s.n += 1\n    return 1\n}\nval z = f()'),
    'lam in lam': (True, 'val f = func() -> Int {\n    val g = func() -> Int { return bump(p.x) }\n    return g()\n}\nval z = f()'),
    'lam in lam look': (False, 'val f = func() -> Int {\n    val g = func() -> Int { return p.x.n }\n    return g()\n}\nval z = f()'),
    'copy': (False, 'val z = p.box.copy()'),
    'copy bump': (True, 'val z = p.box.copy()\nval y = z.poke()'),
    'copy block': (True, 'val f = func() -> Int {\n    val c = w\n    return 1\n}\nval z = f()'),
    'copy block map': (True, 'val z = [1].map(func(k: Int) -> Int {\n    val c = w\n    return k\n})'),
    'copy block read': (True, 'val z = [1].map(func(k: Int) -> Int { return w.p.n })\nif i == 0 { val c = w }'),
    'copy block lam read': (True, 'val f = func() -> Int { return w.p.n }\nval z = f()\nif i == 0 { val c = w }'),
    'copy block lam read 1': (False, 'val f = func() -> Int { return w.p.n }\nif i == 0 {\n    val c = w\n    val z = f()\n}'),
    'lam returns handle': (True, 'val f = func() -> shared X { return p.x }\nf().n += 1'),
    'lam returns handle up': (True, 'val f = func() -> shared X { return p.x }\nval y = f()\ny.up()'),
    'lam param': (True, 'val f = func(x: shared X) { x.n += 1 }\nf(p.x)'),
    'lam param look': (False, 'val f = func(x: shared X) -> Int { return x.n }\nval z = f(p.x)'),
    'var lam': (True, 'var f = func() -> Int { return p.x.n }\nif i == 1 { f = func() -> Int { return bump(p.x) } }\nval z = f()'),
    'list of lam': (True, 'val fs = [func() -> Int { return bump(p.x) }]\nval z = fs[0]()'),
    'spawn in lam': (True, 'val f = func() -> Int {\n    val t = spawn("a") { return bump(p.x) }\n    return await t\n}\nval z = f()'),
}
LOCKED = '''import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
object Q {
    var x: Int
    var y: Int
    init() {
        self.x = 0
        self.y = 0
    }
    readonly func sum() -> Int { return self.x + self.y }
}
object Sheet {
    var q: Q
    var o: Q?
    init() {
        self.q = Q()
        self.o = null
    }
}
object Big { val q: Q }
object Of {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { self.p.q.x += 1 }
}
func keep(q: Q) -> Q { return q }
func look(q: Q) -> Int { return q.x }
func lock2(m: Mutex[Int], q: Q) -> Int {
    val g = m.lock()
    return q.x
}
func lock3(q: Q, m: Mutex[Int]) -> Int {
    val g = m.lock()
    return q.x
}
func work(on: AtomicInt, b: W, o: Of, m: Mutex[Int], m2: Mutex[Int]) {
    for i in range(8) parallel {
        if i < 2 { if on.get() == 2 { val c = b } }
        if i == 7 { if on.get() == 3 { on.set(2) } }
        if i == 3 {
            val g = m.lock()
            val c = o
        }
        if i == 4 {
%s
        }
    }
}
func main() {
    val p = shared Page()
    work(AtomicInt.new(0), W(p), Of(shared Sheet()), Mutex(0), Mutex(0))
}
'''
LOCKED_BODIES = {
    'plain': (None, 'val z = o.p.q.x'),
    'whole': (None, 'val z = o.p.q'),
    'list': (None, 'val z = [o.p.q]'),
    'call': (None, 'val z = keep(o.p.q)'),
    'look': (None, 'val z = look(o.p.q)'),
    'method': (None, 'val z = o.p.q.sum()'),
    'big': (None, 'val z = Big(o.p.q)'),
    'otherlock': (True, 'val g = m2.lock()\nval z = o.p.q'),
    'inner': (True, 'if on.get() < 9 {\n    val g = m.lock()\n}\nval z = o.p.q'),
    'argslock': (True, 'val z = lock2(m, o.p.q)'),
    'argslock2': (True, 'val z = lock3(o.p.q, m)'),
    'print': (None, 'println("{o.p.q.x}")'),
    'lam': (None, 'val f = func() -> Int { return o.p.q.x }\nval z = f()'),
    'lam2': (None, 'val s = o.p\nval f = func() -> Q { return s.q }\nval z = f()'),
    'sheet': (None, 'val s = o.p\nval z = s.q'),
    'both': (False, 'val g = m.lock()\nval z = o.p.q\nval h = m2.lock()\nval y = o.p.q'),
    'temp': (False, 'val z = m.lock().get() + o.p.q.x'),
    'then': (True, 'var z = 0\nif on.get() < 9 {\n    val g = m.lock()\n    z = o.p.q.x\n}\nval w = o.p.q'),
    'copyall': (None, 'val z = [o.p.q, o.p.q]'),
    'opt': (None, 'var z: Q? = null\nz = o.p.q'),
    'tern': (None, 'val z = [1].map(func(k: Int) -> Int { return o.p.q.x })'),
    'ret': (None, 'val z = o.p.q.sum() + 1'),
    'for': (None, 'for k in range(3) { val z = o.p.q }'),
    'match': (None, 'match o.p.q.x {\n    0 -> { }\n    else -> { }\n}'),
}
# A `copy` block writes what the call reads, or another field.
BLOCKS = '''object Q {
    var x: Int
    init() { self.x = 0 }
}
object Sheet {
    var n: Int
    var s: String
    var q: Q
    var xs: [Int]
    init() {
        self.n = 0
        self.s = "ab"
        self.q = Q()
        self.xs = [1, 2]
    }
}
object W {
    val p: shared Sheet
    init(p: shared Sheet) { self.p = p }
    copy { %s }
}
func run(b: W) {
    for i in range(3) parallel {
        if i == 0 { val c = b }
        if i == 1 {
            %s
        }
    }
}
func main() { run(W(shared Sheet())) }
'''
BLOCKS_BODIES = (
    ('len', 'self.p.s = "x{self.p.n}"', 'val z = b.p.s.len()'),
    ('contains', 'self.p.s = "x{self.p.n}"', 'val z = b.p.s.contains("a")'),
    ('qcopy', 'self.p.q.x += 1', 'val z = b.p.q.copy()'),
    ('map', 'self.p.xs[0] = 4', 'val z = b.p.xs.map(func(k: Int) -> Int { return k + 1 })'),
    ('filter', 'self.p.xs[0] = 4', 'val z = b.p.xs.filter(func(k: Int) -> Bool { return k > 1 })'),
)
GAPS = {"look", "copy block lam read 1", "lam param look"}


def indent(text, by):
    return "\n".join(" " * by + line for line in text.split("\n"))


def programs():
    for name, text in ALONE_BODIES.items():
        yield name, False, ALONE % indent(text, 8)
    for name, (race, text) in CALLS_BODIES.items():
        yield name, race or name in GAPS, CALLS % indent(text, 8)
    for name, (race, text) in LOCKED_BODIES.items():
        if race is not None:
            yield name, race, LOCKED % indent(text, 12)
            continue
        yield name, True, LOCKED % indent(text, 12)
        yield name + " locked", False, LOCKED % indent("val g = m.lock()\n" + text, 12)
    for name, block, text in BLOCKS_BODIES:
        yield name, True, BLOCKS % (block, text)
        yield name + ", another field", False, BLOCKS % ("self.p.n += 1", text)


def main():
    ironc = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as folder:
        def wrong(item):
            k, (name, race, text) = item
            path = os.path.join(folder, "p%d.iron" % k)
            with open(path, "w") as f:
                f.write(text)
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if codes == ({"E0379"} if race else set()) and bool(codes) == (p.returncode != 0):
                return None
            return "%s (%s): %s\n%s" % (name, "race" if race else "right", sorted(codes) or p.returncode, text)
        all_of = list(programs())
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            bad = [b for b in pool.map(wrong, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    races = sum(race for _, race, _ in all_of)
    print("turn_only_reads_matrix %s: %d races, %d correct programs, %d wrong" % ("FAILED" if bad else "OK", races, len(all_of) - races, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
