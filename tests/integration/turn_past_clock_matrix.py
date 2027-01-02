#!/usr/bin/env python3
"""Turns that copy one value of unknown contents, whose block asks before it
writes, after a call of the clock, and by two ways to one entry (#4155).

Every turn of a parallel `for` copies a value that a parameter brings, so
nothing says what it holds. The `copy` or `drop` block of each of BLOCKS writes
the page it has a handle to, for some values only. (Each value is made where it
is put, so that no block ran before the loop: `every other` would do nothing.)
Each of WAYS copies the value, and AROUND is what the turn does besides: it
reads a clock, asks for a random number, writes to the log or waits. Checked in
each mode as

    race       all turns copy the one value: refused with E0379 or E0380
    held       one lock is held around all that the turn does: accepted without
               the checker
    once       only one turn does it: the same
    own        each turn has a value of its own: the same

PAIRS are two ways to the entries of one map or list, one for the even turns
and one for the odd ones, and what is expected of them. BESIDE are loops over a
value that `main` fills by the clock, some with another value beside it.

GAPS are races that are accepted. Take a line off with the fix.

Usage: turn_past_clock_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import time
import math
import log
object Page {
    var n: Int
    init() { self.n = 0 }
}
func hit(p: shared Page) { p.n += 1 }
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %s
}
val GATE = Mutex(0)
func work(m: %s) {
    val before = Time.now_ns()
    for i in range(8) parallel {
%s
    }
}
func main() {
    val p = shared Page()
%s
    work(m)
    print("{p.n}\\n")
}
'''

BLOCKS = {
    "at once": "self.p.n += 1",
    "always true": "if self.p.n >= 0 { self.p.n += 1 }",
    "every other": "if self.p.n % 2 == 0 { hit(self.p) }",
    "read before": "val was = self.p.n\n        if was < 1000000 { self.p.n = was + 1 }",
}

LIST = ("[W]", "    var m: [W] = []\n    m.push(W(p))")
LONG = ("[W]", "    var m: [W] = []\n    for i in range(4) { m.push(W(p)) }")
MAP = ("Map[Int, W]", "    var m: Map[Int, W] = Map()\n    m.put(0, W(p))\n    m.put(1, W(p))")
WAYS = {
    "a value": ("W", "    val m = W(p)", "val c = m"),
    "an optional": ("W?", "    val m: W? = W(p)", "val c = m"),
    "a list": LIST + ("val c = m.copy()",),
    "an element": LIST + ("if m.len() > 0 { val c = m[0] }",),
    "filter": LIST + ("val c = m.filter(func(x: W) -> Bool { return true })",),
    "map": LIST + ("val c = m.map(func(x: W) -> W { return x })",),
    "a map": MAP + ("val c = m.copy()",),
    "values": MAP + ("val c = m.values()",),
    "an entry": MAP + ("if m.has(0) { val c = m.get(0) }",),
}

AROUND = {
    "alone": "%s",
    "clock before": "val t = Time.now_ms()\n%s",
    "clock after": "%s\nval t = Time.now_ms()",
    "clock asked": "if Time.now_ns() - before > 0 {\n%s\n}",
    "random": "val r = Math.random_int(0, 9)\n%s",
    "log": 'Log.debug("turn")\n%s',
    "sleep": "Time.sleep(0)\n%s",
}

GET, OTHER = "if m.has(0) { val c = m.get(0) }", "if m.has(1) { val c = m.get(1) }"
PAIRS = {
    "get, values": (MAP, GET, "val c = m.values()", True),
    "get, copy": (MAP, GET, "val c = m.copy()", True),
    "get, loop": (MAP, GET, "for (k, v) in m { val c = v }", True),
    "get, get": (MAP, GET, GET, True),
    "element, copy": (LONG, "if m.len() > 3 { val c = m[3] }", "val c = m.copy()", True),
    "get, len": (MAP, GET, "val c = m.len()", False),
}

# Whole loops over `m`, of which nothing says how much is in it, beside another
# value `b` with a block of its own: (the block of `W`, the block of `X`, the type
# of `m`, the turns, what a turn does, is it a race).
N, ASKS, TIMED = "self.p.n += 1", "if self.p.n >= 0 { hit(self.p) }", "if Time.now_ms() % 2 == 0 { hit(self.p) }"
LOCKS = "val g = GATE.lock()\n        self.p.n += 1"
L, M = "[W]", "Map[Int, W]"
BESIDE = {
    "has, get": (N, N, M, 8, "if m.has(2) { val c = m.get(2) }", True),
    "has, get, in two turns": (N, N, M, 2, "if m.has(2) { val c = m.get(2) }", True),
    "has, values": (N, N, M, 8, "if m.has(2) { val c = m.values() }", True),
    "has, other": (N, N, M, 8, "if m.has(2) { val c = b }", True),
    "has not, other": (N, N, M, 8, "if m.has(0) { val t = Time.now_ms() } else { val c = b }", True),
    "has, get, that asks": (ASKS, N, M, 8, "if m.has(0) { val c = m.values() }", True),
    "own entry": (N, N, M, 8, "if m.has(i) { val c = m.get(i) }", False),
    "own element, other": (N, ASKS, L, 8, "if m.len() > i { val c = m[i] }\nval d = b", True),
    "own element": (ASKS, N, L, 8, "if m.len() > i { val c = m[i] }", False),
    "own element, all": (N, N, L, 2, "if m.len() > i { val c = m[i] }\nval d = m.copy()", True),
    "own entry, all": (ASKS, N, M, 2, "if i % 2 == 0 { if m.has(i) { val c = m.get(i) } }\nval d = m.copy()", True),
    "a later turn, all": (ASKS, ASKS, M, 2, "if i > 0 { val c = b }\nval d = m.copy()", True),
    "all or has, other": (N, N, M, 4, "if i == 3 {\n    val c = m.copy()\n} else {\n    if m.has(2) { val c = m.copy() }\n}\nval d = b", True),
    "a clock in the block": (TIMED, N, L, 8, "val c = m.copy()", True),
    "a clock in the block, map": (TIMED, N, M, 8, "for (k, v) in m { val c = v }", True),
    "a clock in the block, held": (TIMED, N, M, 8, "val g = GATE.lock()\nfor (k, v) in m { val c = v }", False),
    "other, a clock in the block": (TIMED, ASKS, L, 4, "val c = b\nval d = m.copy()", True),
    "a clock in the block, other": (TIMED, N, M, 4, "val c = m.values()\nval d = b", True),
    "a lock in the block": (LOCKS, N, L, 4, "val c = m.copy()", False),
    "a lock in the block, other": (LOCKS, N, L, 2, "{ val c = m.copy() }\nval d = m.filter(func(w: W) -> Bool { return true })\nval e = b", True),
    "a condition on the entry": (ASKS, N, M, 8, "for (k, v) in m { if v.id == 1 { val c = v } }", True),
    "a condition on the entry, held": (ASKS, N, M, 8, "val g = GATE.lock()\nfor (k, v) in m { if v.id == 1 { val c = v } }", False),
    "a condition on the entry, once": (ASKS, N, M, 8, "if i == 3 { for (k, v) in m { if v.id == 1 { val c = v } } }", False),
    "a condition on the element": (ASKS, N, L, 8, "for v in m { if v.id == 1 { val c = v } }", True),
}
# Two turns ask different things about one number, a turn asks more than three
# things, or asks again what others changed under a lock (#4164).
FILTER, MAYBE = "val d = m.filter(func(w: W) -> Bool { return true })", "if Time.now_ms() %% 2 == 0 {\n    if Time.now_ns() %% 3 == 0 {\n        if Time.now_ms() %% 5 == 0 { %s }\n    }\n}"
BESIDE.update({
    "two lengths": (N, N, L, 2, "if m.len() > i { val c = m[i] }\n" + FILTER, True),
    "two lengths, that asks": (ASKS, N, L, 2, "if m.len() > i { val c = m[i] }\n" + FILTER, True),
    "two lengths, other": (N, N, M, 2, "if m.len() > i { val c = b }", True),
    "two lengths plus": (N, N, L, 2, "if m.len() + 1 > i { val c = b }", True),
    "one length each": (N, N, L, 8, "if m.len() == i { val c = b }", False),
    "one length each, plus": (N, N, L, 8, "if m.len() + 1 == i { val c = b }", False),
    "one length each, a span": (N, N, L, 8, "if m.len() > i { if m.len() < i + 2 { val c = b } }", False),
    "short or long": (N, N, L, 2, "if i == 0 { if m.len() < 4 { val c = b } } else { if m.len() > 3 { val c = b } }", False),
    "short or long, plus": (N, N, L, 2, "if i == 0 { if m.len() + 1 < 5 { val c = b } } else { if m.len() - 1 > 2 { val c = b } }", False),
    "twice no odd number": (N, N, L, 2, "if i == 0 { if m.len() * 2 < 2 { val c = b } } else { if m.len() * 2 > 0 { if m.len() * 2 < 2 { val c = b } } }", False),
    "the last turn": (N, N, L, "m.len()", "if m.len() - 1 <= i { val c = b }", False),
    "the last turn, shorter": (N, N, L, "m.len() - 1", "if m.len() - 2 <= i { val c = b }", False),
    "not the last turn": (N, N, L, "m.len()", "if m.len() - 1 > i { val c = b }", True),
    "four answers": (ASKS, N, L, 8, MAYBE % "val c = m.copy()", True),
    "four answers, held": (ASKS, N, L, 8, "val g = GATE.lock()\n" + MAYBE % "val c = m.copy()", False),
    "four answers, once": (ASKS, N, L, 8, "if i == 2 {\n%s\n}" % (MAYBE % "val c = m.copy()"), False),
    "four answers, own": (ASKS, N, L, 8, MAYBE % "if m.len() > i { val c = m[i] }", False),
    "a lock before": (N, ASKS, L, 8, "GATE.lock().set(1)\nval c = b", True),
    "claimed under a lock": (N, N, L, 8, "var mine = false\n{\n    val g = GATE.lock()\n    if g.get() == 0 {\n        g.set(1)\n        mine = true\n    }\n}\nif mine { val c = b }", False),
    "counted under a lock": (N, N, L, 8, "var at = 0\n{\n    val g = GATE.lock()\n    at = g.get() + 1\n    g.set(at)\n}\nif at + 1 == 2 { val c = b }", False),
    "another answer, no matter": (N, N, L, 2, "if i == 1 { if m.len() > 2 { val t = Time.now_ms() } }\nval c = b", True),
})
# The last turn that lets go of a lock may go on without it: the locked copy of
# each turn is none that it makes in the place of the other one.
OUT = "var t = 0\n{\n    val g = GATE.lock()\n    t = g.get() + 1\n    g.set(t)\n    val c = b\n}\n"
BESIDE.update({
    "last out": (N, N, L, 8, OUT + "if t == 8 { val c = b }", False),
    "last out, that asks": (N, ASKS, L, 8, OUT + "if t >= 8 { val c = b }", False),
    "last out of as many": (N, N, L, "m.len()", OUT + "if t == m.len() { val c = b }", False),
    "last out of as many, that asks": (N, ASKS, L, "m.len()", OUT.replace(" + 1", "").replace("g.set(t)", "g.set(t + 1)") + "if t == m.len() - 1 { val c = b }", False),
    "last out, told under the lock": (N, N, L, 8, "var last = false\n{\n    val g = GATE.lock()\n    g.set(g.get() + 1)\n    last = g.get() == 8\n    val c = b\n}\nif last { val c = b }", False),
    "last out, whatever": (N, N, L, 8, OUT + "if t == 8 { val c = b } else { val c = b }", True),
    "not under the lock": (N, N, L, 8, OUT + "val c = b", True),
})
# What the function makes of a number, or asks about it, before the loop: then it
# is not any number (what stands before the loop, and what a turn does).
FEW = "if m.len() > i { val c = b }"
BEFORE = {
    "the last turn, by a name": (L, "m.len()", "val last = m.len() - 1", "if i >= last { val c = b }", False),
    "a guard": (L, 8, "if m.len() > 1 { return }", FEW, False),
    "an assert": (L, 8, "assert(m.len() < 2)", FEW, False),
    "at most one": (L, 8, "var few = m.len()\nif few > 1 { few = 1 }", "if few > i { val c = b }", False),
    "one of two": (L, 8, "val few = m.len() % 2", "if few > i { val c = b }", False),
    "one": (L, 8, "val one = shared Page()\none.n = 1", "if one.n > i { val c = b }", False),
    "opposite flags": (L, 2, "val many = m.len() > 3", "if i == 0 { if many { if m.len() < 99 { val c = b } } } else { if m.len() <= 3 { val c = b } }", False),
    "alone": (L, "m.len()", "val alone = m.len() < 2", "if i == 0 { val c = b } else { if alone { val c = b } }", False),
    "something else": (L, 8, "val t = Time.now_ms()", FEW, True),
}
# The same with a `drop` block, and what is another matter there.
DROPS = {
    "lock between": (ASKS, N, L, 8, "val v = b\nval g = GATE.lock()\nval u = b", True),
    "lock before": (ASKS, N, L, 8, "val g = GATE.lock()\nval v = b\nval u = b", False),
    "a lock for each": (ASKS, N, L, 8, "{\n    val g = GATE.lock()\n    val v = b\n}\n{\n    val g = GATE.lock()\n    val u = b\n}", False),
    "two lengths": (N, N, L, 2, "if m.len() > i { val c = b }", True),
}
BESIDE_HEAD = HEAD[:HEAD.index("object W {")] + '''val GATE = Mutex(0)
object W {
    val p: shared Page
    val id: Int
    init(p: shared Page, id: Int) {
        self.p = p
        self.id = id
    }
    copy {
        %s
    }
}
object X {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { %s }
}
func work(m: %s, b: X) {
    -- before
    for i in range(%s) parallel {
%s
    }
}
func main() {
    var m: %s = %s
    for i in range(Time.now_ms() %% 9) { %s }
    work(m, X(shared Page()))
}
'''

GAPS = set()


def indent(body, by):
    return "\n".join(" " * by + line if line else line for line in body.split("\n"))


def call(args):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def program(kind, block, holder, turn):
    body = "%s { %s }" % (kind, BLOCKS[block])
    return HEAD % (body, holder[0], indent(turn, 8), holder[1])


def cells():
    """(name, text, is it refused, modes)"""
    every, off = ("off", "on", "strict"), ("off",)   # (the checker refuses to give `m` to `work`, whatever a turn does)
    for kind in ("copy", "drop"):
        for block in BLOCKS:
            for way, (of, make, copies) in WAYS.items():
                holder = (of, make)
                for around, frame in AROUND.items():
                    name, turn = "%s, %s, %s, %s" % (kind, block, way, around), frame % copies
                    yield name + ", race", program(kind, block, holder, turn), True, every
                    if around in ("alone", "clock before", "clock asked"):
                        yield (name + ", held", program(kind, block, holder, "{\n    val g = GATE.lock()\n%s\n}" % indent(turn, 4)),
                               False, off)
                        yield name + ", once", program(kind, block, holder, "if i == 3 {\n%s\n}" % indent(turn, 4)), False, off
                    if way == "a value" and around != "alone":
                        yield (name + ", own", program(kind, block, holder, "val o = W(shared Page())\n" + frame % "val c = o"),
                               False, off)
            for pair, (holder, one, two, race) in PAIRS.items():
                turn = "if i %% 2 == 0 {\n%s\n} else {\n%s\n}" % (indent(one, 4), indent(two, 4))
                alone = "if i == 2 {\n%s\n}\nif i == 3 {\n%s\n}" % (indent(one, 4), indent(two, 4))
                name = "%s, %s, %s" % (kind, block, pair)
                yield name, program(kind, block, holder, alone), race, every if race else off
                yield name + ", all", program(kind, block, holder, turn), True, every


def beside():
    for name, (w, x, of, turns, body, race) in BESIDE.items():
        fill = ("Map()", "m.put(i, W(shared Page(), i))") if of == M else ("[]", "m.push(W(shared Page(), i))")
        yield name, BESIDE_HEAD % ((w, x, of, turns, indent(body, 8), of) + fill), race, ("off",)
    for name, (of, turns, before, body, race) in BEFORE.items():
        for asks in (N, ASKS):
            text = BESIDE_HEAD % (N, asks, of, turns, indent(body, 8), of, "[]", "m.push(W(shared Page(), i))")
            yield ("before, " + name + (", that asks" if asks is ASKS else ""), text.replace("    -- before", indent(before, 4)), race, ("off",))
    # The same in a loop around it, which says how many there are.
    text = BESIDE_HEAD % (N, N, L, 8, indent(FEW, 8), L, "[]", "m.push(W(shared Page(), i))")
    yield "around, a condition", text.replace("    -- before", "    if m.len() < 2 {").replace("\n    }\n}\nfunc main", "\n    }\n    }\n}\nfunc main"), False, ("off",)
    for name, (w, x, of, turns, body, race) in DROPS.items():
        text = BESIDE_HEAD % (w, w, of, turns, indent(body, 8), of, "[]", "m.push(W(shared Page(), i))")
        yield "drop, " + name, text.replace("copy {", "drop {"), race, ("off",)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--keep", help="write the programs into this directory")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    todo, bad = list(cells()) + list(beside()), []
    with tempfile.TemporaryDirectory() as tmp:
        where = a.keep or tmp
        os.makedirs(where, exist_ok=True)

        def one(at):
            name, text, want, modes = todo[at]
            path = os.path.join(where, "c%d.iron" % at)
            with open(path, "w") as f:
                f.write("-- %s\n" % name if a.keep else "")
                f.write(text)
            for mode in modes:
                code, out = call([ironc, "check", "--borrow-check=" + mode, path])
                codes = set(re.findall(r"error\[(E\d+)\]", out))
                if name in GAPS:
                    if code:
                        return "%s, %s: in GAPS and refused: take it off" % (mode, name)
                elif want and not codes:
                    return "%s, %s: a race is accepted" % (mode, name)
                elif want and not codes <= {"E0379", "E0380"} or not want and code:
                    return "%s, %s: %s: %s" % (mode, name, "another error" if want else "a correct program is refused", out[:400])
            return None

        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad += [b for b in ex.map(one, range(len(todo))) if b]
    for b in bad:
        print(b)
    print("turn_past_clock_matrix %s: %d loops, %d wrong" % ("FAILED" if bad else "OK", len(todo), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
