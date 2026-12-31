#!/usr/bin/env python3
"""Turns of a parallel `for` over one value whose contents are not known (#4135).

`m` is a list, a map, an optional or an enum that a function fills by the
clock, or a parameter. The turns copy it, or parts of it, in every way: under
conditions, in loops, in a `defer`, in a task, beside a lock and under one. The
`copy` or the `drop` block of what is in it writes a page that this value
alone has a handle to. An interpreter of its own (Run) says which pages each
turn writes and under which locks, for each length that `m` may have:

  - a loop in which no two turns can race, whatever `m` holds, is accepted;
  - one in which they can is refused with E0379 or E0380. Where that needs
    two facts that are not known the checker may miss it, so up to MISSED of
    a hundred may be accepted.

With --wide the same loops also call a clock, the log and `Math`, ask a clock
whether to do something, name the entry of a map with the number of the turn,
and have a block that writes only when it finds some number (#4155). There are
more facts at once in these: up to MISSED_WIDE of a hundred may be accepted.

The interpreter is held against the program first: loops are compiled with
turns that run one after the other, and each page has the count that it says.

Usage: turn_unknown_fuzz.py IRONC OUT_DIR FIRST LAST [-jN] [--mode off|on|strict] [--wide] [--list]
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys

MISSED = 5      # of a hundred
MISSED_WIDE = 20
COUNTED = 60    # programs that are run

HEAD = '''import time
import math
import log
object Page {
    var n: Int
    init() { self.n = 0 }
}
var PAGES: [shared Page] = []
func page() -> shared Page {
    val p = shared Page()
%(keep)s    return p
}
func hit(p: shared Page) { p.n += 1 }
val GATE = Mutex(0)
val SIDE = Mutex(0)
object W {
    val p: shared Page
    val id: Int
    init(p: shared Page, id: Int) {
        self.p = p
        self.id = id
    }
    %(block)s { %(hit)s }
}
enum E {
    A(W),
    B
}
func fresh() -> W { return W(shared Page(), 0) }
func mklist(n: Int) -> [W] {
    var l: [W] = []
    for i in range(n) { l.push(W(page(), i)) }
    return l
}
func mkmap(n: Int) -> Map[Int, W] {
    var l: Map[Int, W] = Map()
    for i in range(n) { l.put(i, W(page(), i)) }
    return l
}
func mkopt(n: Int) -> W? {
    if n == 0 { return null }
    return W(page(), 0)
}
func mkenum(n: Int) -> E {
    if n == 0 { return E.B }
    return E.A(W(page(), 0))
}
'''
TYPES = {"list": "[W]", "map": "Map[Int, W]", "opt": "W?", "enum": "E"}
# The ways to copy, by the kind of `m`: %(z)s is a new name. What they copy: ALL
# that is there, the FIRST one, or the one with the number of the turn (OWN).
# True: the copy is there to the end of the block around it, and else it is
# gone at once.
ALL, FIRST, OWN = range(3)
USES = {
    "list": [("val %(z)s = m.copy()", ALL, True),
             ("if m.len() > 0 { val %(z)s = m[0] }", FIRST, False),
             ("if m.len() > 0 { val %(z)s = m.get(0) }", FIRST, False),
             ("if m.len() > 0 { val %(z)s = m[0..1] }", FIRST, False),
             ("if m.len() > i { val %(z)s = m[i] }", OWN, False),
             ("val %(z)s = m.filter(func(w: W) -> Bool { return true })", ALL, True),
             ("val %(z)s = m.map(func(w: W) -> W { return w })", ALL, True),
             ("for %(z)sw in m { val %(z)s = %(z)sw }", ALL, False)],
    "map": [("val %(z)s = m.copy()", ALL, True),
            ("val %(z)s = m.values()", ALL, True),
            ("if m.len() > 0 { val %(z)s = m.get(0) }", FIRST, False),
            ("for (%(z)sk, %(z)sw) in m { val %(z)s = %(z)sw }", ALL, False)],
    "opt": [("val %(z)s = m", ALL, True)],
    "enum": [("val %(z)s = m", ALL, True),
             ("match m {\n    E.A(%(z)sw) -> { val %(z)s = %(z)sw }\n    E.B -> { }\n}", ALL, False)],
}
# What --wide adds. A block that writes, but asks first:
ASKS = ["if self.p.n >= 0 { hit(self.p) }", "if self.p.n % 2 == 0 { hit(self.p) }", "val was = self.p.n\n        if was < 1000000 { self.p.n = was + 1 }"]
# calls that order nothing, %(z)s is a new name:
CALLS = ["val %(z)s = Time.now_ms()", "Time.sleep(0)", "val %(z)s = Math.sqrt(2.0)", "val %(z)s = Math.random_int(0, 9)", "Log.debug(\"turn\")"]
# and conditions that may be so in any turn.
MAYBE = ["Time.now_ms() % 2 == 0", "Time.now_ns() - m0 > 1000", "Math.random_int(0, 1) == 0"]
OWN_ENTRY = ("if m.len() > i { val %(z)s = m.get(i) }", OWN, False)
CONDITIONS = {
    "is": ("i == %d", lambda i, n, k: i == k), "from": ("i >= %d", lambda i, n, k: i >= k),
    "to": ("i < %d", lambda i, n, k: i < k), "half": ("i %% 2 == %d", lambda i, n, k: i % 2 == k),
    "more": ("m.len() > %d", lambda i, n, k: n > k), "just": ("m.len() == %d", lambda i, n, k: n == k),
    "there": ("m != null", lambda i, n, k: n > 0), "none": ("m == null", lambda i, n, k: n == 0),
}


class Loop:
    """A loop: what a turn does, as a tree."""

    def __init__(self, seed, wide=False):
        self.r = random.Random(seed)
        self.kind = self.r.choice(list(TYPES))
        self.block = self.r.choice(["copy", "drop"])
        self.turns = self.r.choice([2, 3, 4])
        self.param = self.r.random() < .5
        self.names = 0
        self.body = self.statements(0, False)
        self.asks, self.maybes = None, 0
        if wide:
            self.r = random.Random("wide %d" % seed)
            self.asks = self.r.choice([None] + ASKS)
            self.body = self.widened(self.body)

    def widened(self, body):
        out = []
        for s in body:
            if self.r.random() < .35:
                out.append(("call", self.r.choice(CALLS), self.name()))
            if s[0] == "use" and self.kind == "map" and self.r.random() < .3:
                s = ("use", OWN_ENTRY, s[2])
            elif s[0] != "defer":
                s = tuple(self.widened(p) if isinstance(p, list) and p else p for p in s)
            if s[0] in ("use", "if", "for", "block") and self.maybes < 3 and self.r.random() < .2:
                s = ("maybe", self.maybes, self.r.choice(MAYBE), [s])
                self.maybes += 1
            out.append(s)
        return out

    def name(self):
        self.names += 1
        return "v%d" % self.names

    def use(self):
        return ("use", self.r.choice(USES[self.kind]), self.name())

    def condition(self):
        among = [("is", 5), ("from", 4), ("half", 2), ("to", 5)]
        among += [("more", 3), ("just", 3)] if self.kind in ("list", "map") else [("there", 1), ("none", 1)] if self.kind == "opt" else []
        name, k = self.r.choice(among)
        return name, self.r.randrange(k)

    def statements(self, depth, held):
        out = []
        for _ in range(self.r.choice([1, 1, 2, 3])):
            k = self.r.random()
            if depth > 2 or k < .42:
                out.append(self.use())
            elif k < .52:
                out.append(("fresh", self.name()) if held else ("touch", self.r.choice(["GATE", "SIDE"])))
            elif k < .62 and not held:
                out.append(("lock", self.r.choice(["GATE", "GATE", "SIDE"]), self.name()))
                held = True
            elif k < .74:
                out.append(("if", self.condition(), self.statements(depth + 1, held),
                            self.statements(depth + 1, held) if self.r.random() < .35 else []))
            elif k < .80:
                out.append(("block", self.statements(depth + 1, held)))
            elif k < .86:
                out.append(("for", self.name(), self.r.choice([1, 2, 3]), self.statements(depth + 1, held)))
            elif k < .92:
                out.append(("fresh", self.name()))
            elif k < .96 and not held:
                out.append(("defer", [self.use()]))
            else:
                out.append(("task", self.name(), self.statements(depth + 2, held)))
        return out


def names_m(body):
    """Does a task with this body have a copy of `m`?"""
    for s in body:
        if s[0] == "use" or (s[0] == "if" and s[1][0] in ("there", "none", "more", "just")) or any(isinstance(p, list) and names_m(p) for p in s):
            return True
    return False


def text(body, by):
    out = ""
    for s in body:
        k = s[0]
        if k == "use":
            t = s[1][0] % {"z": s[2]}
        elif k == "touch":
            t = s[1] + ".lock().set(1)"
        elif k == "call":
            t = s[1] % {"z": s[2]} if "%(" in s[1] else s[1]
        elif k == "maybe":
            t = "if %s {\n%s}" % (s[2], text(s[3], 4))
        elif k == "lock":
            t = "val %s = %s.lock()" % (s[2], s[1])
        elif k == "fresh":
            t = "val %s = fresh()\nval %sb = %s" % (s[1], s[1], s[1])
        elif k == "if":
            c = CONDITIONS[s[1][0]][0]
            t = "if %s {\n%s}" % (c % s[1][1] if "%" in c else c, text(s[2], 4))
            t += " else {\n%s}" % text(s[3], 4) if s[3] else ""
        elif k == "block":
            t = "{\n%s}" % text(s[1], 4)
        elif k == "for":
            t = "for %s in range(%d) {\n%s}" % (s[1], s[2], text(s[3], 4))
        elif k == "defer":
            t = "defer {\n%s}" % text(s[1], 4)
        else:
            t = "val %s = spawn(\"t\") {\n%s}\nawait %s" % (s[1], text(s[2], 4), s[1])
        out += "".join(" " * by + line + "\n" for line in t.split("\n"))
    return out


class Run:
    """What the turn `i` does when `m` holds `n` values: the pages it writes,
    each with the locks that are held then."""

    def __init__(self, loop, i, n, answers=0):
        self.loop, self.i, self.n, self.wrote, self.held, self.answers = loop, i, n, [], [], answers
        self.run(loop.body)

    def hit(self, pages):
        self.wrote += [(p, frozenset(self.held)) for p in pages]

    def run(self, body):
        copies = self.loop.block == "copy"
        ends, defers = [], []
        for s in body:
            k = s[0]
            if k == "use":
                _, what, last = s[1]
                there = list(range(self.n))
                pages = there if what == ALL else there[:1] if what == FIRST else [self.i] if self.i < self.n else []
                if copies or not last:
                    self.hit(pages * (2 if doubled(self.loop, s[1]) else 1))
                else:
                    ends.append(pages)
            elif k == "lock":
                self.held.append(s[1])
                ends.append(s[1])
            elif k == "if":
                self.run(s[2] if CONDITIONS[s[1][0]][1](self.i, self.n, s[1][1]) else s[3])
            elif k == "block":
                self.run(s[1])
            elif k == "maybe" and (self.answers >> s[1]) & 1:   # (in a `for` it is one answer for all rounds: they all may)
                self.run(s[3])
            elif k == "for":
                for _ in range(s[2]):
                    self.run(s[3])
            elif k == "defer":
                defers.append(s[1])
            elif k == "task":
                # It has a copy of a `val` that it names, but for a list (which it
                # only reads), and that ends with it.
                own = list(range(self.n)) if self.loop.kind != "list" and names_m(s[2]) else []
                if copies:
                    self.hit(own)
                self.run(s[2])
                if not copies:
                    self.hit(own)
        for d in reversed(defers):
            self.run(d)
        for e in reversed(ends):    # the last one first, a guard as any other
            if isinstance(e, str):
                self.held.remove(e)
            else:
                self.hit(e)


def doubled(loop, use):
    """A `for` over entries and an arm of a `match` have a copy too."""
    return use[1] == ALL and not use[2] and (loop.kind in ("map", "enum"))


def races(loop):
    for n in (0, 1, 2, 3, 5) if loop.kind in ("list", "map") else (0, 1):
        turns = [[w for a in range(1 << loop.maybes) for w in Run(loop, i, n, a).wrote] for i in range(loop.turns)]
        for a in range(len(turns)):
            for b in range(a):
                if any(p == q and not (h & k) for p, h in turns[a] for q, k in turns[b]):
                    return True
    return False


def program(loop):
    turns = "    for i in range(%d) parallel {\n%s    }\n" % (loop.turns, text(loop.body, 8))
    out = HEAD % {"block": loop.block, "keep": "", "hit": loop.asks or "hit(self.p)"}
    make = "    val m = mk%s(Time.now_ms() %% 9)\n" % loop.kind
    if loop.maybes:
        turns = "    val m0 = Time.now_ns()\n" + turns
    if loop.param:
        return out + "func work(m: %s) {\n%s}\nfunc main() {\n%s    work(m)\n}\n" % (TYPES[loop.kind], turns, make)
    return out + "func main() {\n%s%s}\n" % (make, turns)


def counts(ironc, out, block, wide):
    """The pages of COUNTED loops, as compiled and as Run has them."""
    loops = [l for l in (Loop(k, wide) for k in range(COUNTED * 8)) if l.block == block and not l.maybes][:COUNTED]
    source, want = HEAD % {"block": block, "keep": "    PAGES.push(p)\n", "hit": ASKS[0] if wide else "hit(self.p)"}, []
    for at, l in enumerate(loops):
        n = at % 3 if l.kind in ("list", "map") else at % 2
        source += "func f%d() {\n    PAGES.clear()\n    val m = mk%s(%d)\n    for p in PAGES { p.n = 0 }\n    for i in range(%d) {\n%s    }\n" % (
            at, l.kind, n, l.turns, text(l.body, 8))
        source += "    var s = \"%d:\"\n    for p in PAGES { s = \"{s} {p.n}\" }\n    println(s)\n}\n" % at
        pages = [0] * n
        for i in range(l.turns):
            for p, _ in Run(l, i, n).wrote:
                pages[p] += 1
        want.append("%d:%s" % (at, "".join(" %d" % p for p in pages)))
    source += "func main() {\n" + "".join("    f%d()\n" % i for i in range(len(loops))) + "}\n"
    path = os.path.join(out, "counts_%s.iron" % block)
    with open(path, "w") as f:
        f.write(source)
    p = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", path[:-5]], capture_output=True, text=True, timeout=300)
    if p.returncode:
        return ["the loops do not build with `%s`: %s" % (block, (p.stdout + p.stderr)[:2000])]
    p = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=120)
    got = p.stdout.split("\n")[:-1]
    if p.returncode or len(got) != len(want):
        return ["the loops do not run with `%s`: %s" % (block, (p.stdout + p.stderr)[-2000:])]
    return ["%s: the program has %s and the interpreter %s:\n%s" % (block, g, w, text(l.body, 4)) for g, w, l in zip(got, want, loops) if g != w]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--mode", default="off")
    ap.add_argument("--wide", action="store_true")
    ap.add_argument("--list", action="store_true", help="the seeds of the races that are accepted")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.makedirs(a.out, exist_ok=True)

    def one(seed):
        loop = Loop(seed, a.wide)
        path = os.path.join(a.out, "%d.iron" % seed)
        with open(path, "w") as f:
            f.write(program(loop))
        p = subprocess.run([ironc, "check", "--borrow-check=" + a.mode, path], capture_output=True, text=True, timeout=120)
        codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
        race = races(loop)
        if (p.returncode != 0) != bool(codes) or not codes <= {"E0379", "E0380"}:
            return seed, "bad", (p.stdout + p.stderr)[:600]
        if codes and not race:
            return seed, "bad", "a correct program is refused:\n" + text(loop.body, 4)
        os.remove(path)
        return seed, "refused" if codes else "missed" if race else "accepted", ""

    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        ran = [ex.submit(counts, ironc, a.out, block, a.wide) for block in ("copy", "drop")]
        found = list(ex.map(one, range(a.first, a.last + 1)))
        bad = [b for r in ran for b in r.result()]
    bad += ["seed %d: %s" % (seed, why) for seed, how, why in found if how == "bad"]
    n = {how: [seed for seed, h, _ in found if h == how] for how in ("refused", "missed", "accepted")}
    if len(n["missed"]) * 100 > (MISSED_WIDE if a.wide else MISSED) * (len(n["missed"]) + len(n["refused"])):
        bad.append("too many races are accepted: seeds %s" % n["missed"])
    if a.list:
        print("accepted races:", *n["missed"])
    for b in bad:
        print(b)
    print("turn_unknown_fuzz %s%s: %d races refused, %d accepted, %d correct loops accepted, %d wrong"
          % ("--wide " if a.wide else "", "FAILED" if bad else "OK", len(n["refused"]), len(n["missed"]), len(n["accepted"]), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
