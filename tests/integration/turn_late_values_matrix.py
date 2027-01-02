#!/usr/bin/env python3
"""What a loop of 200000 rounds in a turn of a parallel `for` comes to, and what another turn
finds in the middle of it (#4263). `val c = b` writes a page that the turns share, in a `copy`
block. Each shape has two questions: with the first one turns copy `b` at once, with the second
nobody does (or one turn alone). The borrow checker is off.

COMES_TO  each turn has the loop: closures, `defer`, Floats.
MIDDLE    one turn changes an atomic or what a lock holds, the others ask for it meanwhile.
PAGES     a page that each round writes under a lock, and another turn without it.

Usage: turn_late_values_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import atomic
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
val L: Mutex[Int] = Mutex(0)
func asks(f: AtomicInt, n: Int) -> Bool { return f.get() == n }
func bump(f: AtomicInt) {
    for k in range(200000) { val z = f.add(1) }
}
'''

# name | what is asked when they race | and when they do not
COMES_TO = '''
== closure sum | s == 200000 | s == 200001
var s = 0
val g = func(k: Int) -> Int { return k + 1 }
for k in range(200000) { s = g(k) }
== closure adds up | s == 20000100000 | s != 20000100000
var s = 0
val g = func(k: Int) -> Int { return k + 1 }
for k in range(200000) { s += g(k) }
== closure finds a round | s | not s
var s = false
val g = func(k: Int) -> Bool { return k == 150000 }
for k in range(200000) { if g(k) { s = true } }
== closure writes | s == 200000 | s != 200000
var s = 0
val g = func() { s += 1 }
for k in range(200000) { g() }
== two closures write | s == 600000 | s != 600000
var s = 0
val g = func() { s += 1 }
val h = func() { s += 2 }
for k in range(200000) {
    g()
    h()
}
== closure reads at the call | s == 399998 | s == 199999
var s = 0
var t = 1
val g = func(k: Int) -> Int { return k * t }
for k in range(200000) {
    t = 2
    s = g(k)
}
== closure of an outer round | s == 20 | s != 20
var s = 0
for q in range(3) {
    val m = q * 10
    val g = func(k: Int) -> Int { return m }
    for k in range(200000) { s = g(k) }
}
== closure with an if | s == 100000 | s != 100000
var s = 0
val g = func(k: Int) -> Int {
    if k % 2 == 0 { return 1 }
    return 0
}
for k in range(200000) { s += g(k) }
== closure hides a name | s == 599998 | s != 599998
var s = 0
val g = func(k: Int) -> Int { return k + 1 }
for k in range(200000) { s = g(k * 2) + k - 0 }
== closure in a while | s == 200001 | s != 200001
var s = 0
val g = func() { s += 3 }
while s < 200000 { g() }
== defer | s == 200000 | s == 200001
var s = 0
for k in range(200000) {
    defer s += 1
}
== the last defer first | s == t | s != t
var s = 0
for k in range(200000) {
    defer s = s * 2 % 1000003
    defer s += 1
    s += 3
}
var t = 0
for k in range(200000) { t = (t + 4) * 2 % 1000003 }
== defer and continue | s == 300000 | s != 300000
var s = 0
for k in range(200000) {
    defer s += 1
    if k % 2 == 0 { continue }
    s += 1
}
== defer and break | s == 150001 | s != 150001
var s = 0
for k in range(200000) {
    defer s += 1
    if k == 150000 { break }
}
== defer of an inner block | s == 300000 | s != 300000
var s = 0
for k in range(200000) {
    if k % 2 == 0 {
        defer s += 1
        s = s * 1
    }
    s += 1
}
== defer reads late | s == 400000 | s != 400000
var s = 0
for k in range(200000) {
    var q = 1
    defer s += q
    q = 2
}
== Float | s == 100000.0 | s > 100000.0
var s = 0.0
for k in range(200000) { s += 0.5 }
== Float of a round | s | not s
var s = false
var t = 0.0
for k in range(200000) {
    t += 0.5
    if t == 75000.0 { s = true }
}
== Float that is rounded | s > 19999.0 | s > 20001.0
var s = 0.0
for k in range(200000) { s += 0.1 }
== Float32 | s < 19960.0 and s > 19959.0 | s > 20001.0
var s: Float32 = 0.0
for k in range(200000) { s += 0.1 }
== Float product | s > 7.0 and s < 8.0 | s > 8.0
var s = 1.0
for k in range(200000) { s = s * 1.00001 }
== Float of an Int | s == 99999.5 | s == 99999.0
var s = 0.0
for k in range(200000) { s = Float(k) / 2.0 }
== Int of a Float | s == 100000 | s == 100001
var t = 0.0
var s = 0
for k in range(200000) {
    t += 0.5
    s = Int(t)
}
== Float that comes to nothing | s == 0.0 | s > 0.0
var s = 1.0
for k in range(200000) { s = s * 0.5 }
'''
MIDDLE = '''
== set | f.get() == 777 | f.get() == 200777
for k in range(200000) { f.set(k) }
== set late | f.get() == 177777 | f.get() == -177777
for k in range(200000) { f.set(k) }
== set at the end | f.get() == 199999 | f.get() == 200000
for k in range(200000) { f.set(k) }
== set twice as much | f.get() == 1554 | f.get() == 1555
for k in range(200000) { f.set(k * 2) }
== set down | f.get() == 1555 | f.get() == 200001
for k in range(200000) { f.set(200000 - k) }
== set the rest | f.get() == 50 | f.get() == 100
for k in range(200000) { f.set(k % 100) }
== set between | f.get() > 5000 and f.get() < 9000 | f.get() > 0 and f.get() < 5000
for k in range(200000) { f.set(k + 5000) }
== add | f.get() == 777 | f.get() == 200001
for k in range(200000) { val z = f.add(1) }
== add three | f.get() == 3000 | f.get() == 3001
for k in range(200000) { val z = f.add(3) }
== add less | f.get() == -3000 | f.get() == 3000
for k in range(200000) { val z = f.add(-3) }
== get and set | f.get() == 200000 | f.get() == 200001
for k in range(200000) { f.set(f.get() + 1) }
== get and set less | f.get() == -7000 | f.get() == 7000
for k in range(200000) { f.set(f.get() - 1) }
== another name | f.get() == 200000 | f.get() == 200001
for k in range(100000) {
    val z = g.add(1)
    val y = f.add(1)
}
== a lock | L.lock().get() == 777 | L.lock().get() == 200777
for k in range(200000) { L.lock().set(k) }
== two atomics | f.get() == 777 and h.get() == 776 | h.get() == 777 and f.get() == 775
for k in range(200000) {
    f.set(k)
    h.set(k)
}
== asked in a function | asks(f, 777) | asks(f, 200777)
for k in range(200000) { f.set(k) }
== added in a function | f.get() == 777 | f.get() == -777
bump(f)
'''
# name | what turn 1 does when they race | and when they do not
PAGES = '''
== copied late | val x = b.p.n | val x = i
if k == 150000 { val c = b }
== copied, once and late | val c = b | val x = L.lock().get()
if k == 150000 { val c = b }
== copied | val x = b.p.n | val x = i
val c = b
== copied, both | val c = b | val x = L.lock().get()
val c = b
'''


def shapes(text):
    for part in re.split(r"(?m)^== ", text)[1:]:
        top, body = part.split("\n", 1)
        yield [s.strip() for s in top.split("|")] + [body.rstrip("\n").split("\n")]


def indent(lines, by):
    return "".join(" " * by + line + "\n" for line in lines)


def programs():
    for name, race, right, body in shapes(COMES_TO):
        for asks in (race, right):
            yield name, asks == race, indent(body, 8) + "        if %s { val c = b }\n" % asks
    for name, race, right, body in shapes(MIDDLE):
        for asks in (race, right):
            yield name, asks == race, "        if i == 0 {\n%s        } else {\n            if %s { val c = b }\n        }\n" % (indent(body, 12), asks)
    for name, race, right, body in shapes(PAGES):
        for does in (race, right):
            yield name, does == race, ("        if i == 0 {\n            for k in range(200000) {\n                val q = L.lock()\n%s            }\n        }\n"
                                       "        if i == 1 { %s }\n" % (indent(body, 16), does))
    yield "one asks", False, "        if i < 3 {\n            for k in range(200000) { f.set(k) }\n        } else {\n            if f.get() == 777 { val c = b }\n        }\n"


def main():
    ironc = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as folder:
        def wrong(item):
            k, (name, race, body) = item
            path = os.path.join(folder, "p%d.iron" % k)
            with open(path, "w") as f:
                f.write(HEAD + "func run(b: W) {\n    val f = AtomicInt.new(0)\n    val h = AtomicInt.new(0)\n    val g = f\n"
                        "    for i in range(4) parallel {\n" + body + "    }\n}\nfunc main() { run(W(shared Page())) }\n")
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if codes == ({"E0379"} if race else set()) and bool(codes) == (p.returncode != 0):
                return None
            return "%s (%s): %s\n%s" % (name, "race" if race else "right", sorted(codes) or p.returncode, body)
        all_of = list(programs())
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            bad = [b for b in pool.map(wrong, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    races = sum(race for _, race, _ in all_of)
    print("turn_late_values_matrix %s: %d races, %d correct programs, %d wrong" % ("FAILED" if bad else "OK", races, len(all_of) - races, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
