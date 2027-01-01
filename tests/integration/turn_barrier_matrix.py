#!/usr/bin/env python3
"""Turns of a parallel `for` that wait for each other in a loop of their own, `while f.get() < 3
{ }` (#4263). A round of it that does nothing leaves the turn where it was, so every order of
the steps can be looked at. `val c = b` writes the page that all turns share, in a `copy` block.
The borrow checker is off.

WAITS     ways to write the wait. It waits for each turn, or for one too few: that one may still
          be writing under the lock when another turn reads without it.
ORDERS    flags, turnstiles and locks that are made of an atomic.
AGAIN     `main` runs the loop more than once. The second time the flag is up from the start, so
          the turn that waits for it waits no more.

Usage: turn_barrier_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import atomic
import time
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
val M: Mutex[Int] = Mutex(0)
func wait_for(f: AtomicInt, n: Int) { while f.get() < n { } }
func run(b: W) {
    val f = AtomicInt.new(0)
    val g = AtomicInt.new(0)
    val m: Mutex[Int] = Mutex(0)
    for i in range(%d) parallel {
%s    }
}
func main() { run(W(shared Page())) }
'''
WRITES = """{
    val q = M.lock()
    val c = b
}
"""
# (`%d`: how many turns it waits for)
WAITS = {
    "while": "while f.get() < %d { }",
    "a function": "wait_for(f, %d)",
    "break": "while true {\n    if f.get() >= %d { break }\n}",
    "continue": "while true {\n    if f.get() < %d { continue }\n    break\n}",
    "not": "while not (f.get() >= %d) { }",
    "val": "while true {\n    val n = f.get()\n    if n >= %d { break }\n}",
    "two atomics": "while f.get() + g.get() < %d { }",
    "sleep": "while f.get() < %d { Time.sleep(1) }",
    "var": "var n = f.get()\nwhile n < %d { n = f.get() }",
}
# name | race or right | turns
ORDERS = '''
== mutex 3 | race | 4
if i != 9 {
    val q = m.lock()
    val c = b
    q.set(q.get() + 1)
}
while m.lock().get() < 3 { }
val x = b.p.n
== mutex 4 | right | 4
if i != 9 {
    val q = m.lock()
    val c = b
    q.set(q.get() + 1)
}
while m.lock().get() < 4 { }
val x = b.p.n
== flag | right | 4
if i == 0 {
    val c = b
    f.set(1)
}
if i == 1 {
    while f.get() == 0 { }
    val c = b
    g.set(1)
}
if i == 2 {
    while g.get() == 0 { }
    val c = b
}
== flag missing | race | 4
if i == 0 {
    val c = b
    f.set(1)
}
if i == 1 {
    while f.get() == 0 { }
    val c = b
    g.set(1)
}
if i == 2 {
    while f.get() == 0 { }
    val c = b
}
== turnstile | right | 4
while f.get() != i { }
val c = b
val z = f.add(1)
== turnstile early | race | 4
while f.get() != i { }
val z = f.add(1)
val c = b
== turnstile div | race | 4
while f.get() < i / 2 { }
val z = f.add(1)
val c = b
== two barriers | right | 3
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
val x = b.p.n
val y = g.add(1)
while g.get() < 3 { }
if i == 0 { val c = b }
== two barriers short | race | 3
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
val x = b.p.n
val y = g.add(1)
while g.get() < 2 { }
if i == 0 { val c = b }
== spin nested | race | 2
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
for k in range(3) { while f.get() < 1 { } }
val x = b.p.n
== spin nested full | right | 2
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
for k in range(3) { while f.get() < 2 { } }
val x = b.p.n
== spinlock | right | 4
while not f.compare_and_set(0, 1) { }
val c = b
f.set(0)
== spinlock not | race | 3
while not f.compare_and_set(0, 1) { }
f.set(0)
val c = b
== spinlock swap | right | 3
while f.swap(1) == 1 { }
val c = b
f.set(0)
== barrier print | race | 4
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
println("{b.p.n}")
== barrier local | race | 4
if i != 9 {
    val q = m.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
val x = b.p.n
== barrier local full | right | 4
if i != 9 {
    val q = m.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 4 { }
val x = b.p.n
== barrier set by one | race | 4
if i != 2 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
val x = b.p.n
== barrier write after | race | 4
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 3 { }
if i == 0 { val c = b }
== barrier write after full | right | 4
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 4 { }
if i == 0 { val c = b }
== barrier write after two | race | 4
if i != 9 {
    val q = M.lock()
    val c = b
}
val z = f.add(1)
while f.get() < 4 { }
if i < 2 { val c = b }
'''

RUN = '''func run(b: W, f: AtomicInt) {
    for i in range(2) parallel {
        if i == 0 {
            val c = b
            f.set(1)
        }
        if i == 1 {
            while f.get() < 1 { }
            val c = b
        }
    }
}
func raise(f: AtomicInt) { for i in range(2) parallel { f.set(1) } }
func all(b: W, f: AtomicInt) { for k in range(2) { run(b, f) } }
'''
# name | race or right
AGAIN = '''
== once | right
run(b, f)
== twice | race
for k in range(2) { run(b, f) }
== twenty times | race
for k in range(20) { run(b, f) }
== a thousand times | race
for k in range(1000) { run(b, f) }
== two loops | race
for j in range(2) { for k in range(1) { run(b, f) } }
== in a function | race
all(b, f)
== the later ones | race
for k in range(4) { if k > 1 { run(b, f) } }
== two of fifty | race
for k in range(50) { if k == 7 or k == 30 { run(b, f) } }
== one of fifty | right
for k in range(50) { if k == 7 { run(b, f) } }
== a loop of one | right
for k in range(1) { run(b, f) }
== while | race
var k = 0
while k < 2 {
    run(b, f)
    k += 1
}
== written twice | race
run(b, f)
run(b, f)
== another loop after it | race
for k in range(2) {
    run(b, f)
    raise(f)
}
== another loop before it | race
raise(f)
run(b, f)
== taken down | right
for k in range(2) {
    f.set(0)
    run(b, f)
}
== a new one each time | right
for k in range(2) { run(b, AtomicInt.new(0)) }
'''


def indent(text):
    return "".join("        " + line + "\n" for line in text.rstrip("\n").split("\n"))


def programs():
    for name, wait in WAITS.items():
        for turns in (2, 3, 4):
            for short in (1, 0):
                text = "if i != 9 " + WRITES + "val z = f.add(1)\n" + wait % (turns - short) + "\nval x = b.p.n"
                yield "%s, %d of %d" % (name, turns - short, turns), bool(short), HEAD % (turns, indent(text))
    for part in re.split(r"(?m)^== ", ORDERS)[1:]:
        top, text = part.split("\n", 1)
        name, kind, turns = top.split(" | ")
        yield name, kind == "race", HEAD % (int(turns), indent(text))
    top, _ = HEAD.split("func run(b: W)", 1)
    for part in re.split(r"(?m)^== ", AGAIN)[1:]:
        first, text = part.split("\n", 1)
        name, kind = first.split(" | ")
        body = "".join("    " + line + "\n" for line in text.rstrip("\n").split("\n"))
        yield "again: " + name, kind == "race", top + RUN + "func main() {\n    val b = W(shared Page())\n    val f = AtomicInt.new(0)\n" + body + "}\n"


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
    print("turn_barrier_matrix %s: %d races, %d correct programs, %d wrong" % ("FAILED" if bad else "OK", races, len(all_of) - races, len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
