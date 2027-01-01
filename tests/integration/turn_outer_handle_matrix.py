#!/usr/bin/env python3
"""What a `copy` or a `drop` block of a turn writes through a handle of a value
from outside the loop (#4129).

Every turn of a parallel `for` copies one value that the function around the
loop has: a local of `main`, one that a function made, a parameter, a
parameter of a function that nothing calls. Its block writes an object that
the value has a handle to, which no global names. Each of WAYS is a kind of
value and a way to copy it, and is checked in each mode as

    race       all turns copy the one value: refused with E0379 or E0380
    beside     the same beside a lock that is not held at the copy: refused
    own        each turn makes the value: accepted without the checker (which
               refuses a page given to `W(p)` in a turn, whatever is copied)
    held       one lock is held at every copy: accepted
    once       only one turn copies: accepted

`race` and `beside` stand for each of the PLACES. In the place "not called"
nothing says what the value holds, if anything; there each way also stands in
each of AROUND, where two turns still come to it (#4135). That a way runs the block at
all is not taken for granted: each one runs once in a compiled program, which
prints what the page of the value has afterwards.

Those of GAPS are accepted. Take a line off with the fix.

OTHER are single programs, with what is expected of them.

Usage: turn_outer_handle_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''object Page {
    var n: Int
    init() { self.n = 0 }
}
func hit(p: shared Page) { p.n += 1 }
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %(block)s { hit(self.p) }
}
object Mid {
    val page: shared Page
    init(p: shared Page) { self.page = p }
}
object Deep {
    val mid: shared Mid
    init(p: shared Page) { self.mid = shared Mid(p) }
    %(block)s { self.mid.page.n += 1 }
}
object Many {
    val ps: [shared Page]
    init(p: shared Page) { self.ps = [p] }
    %(block)s { for p in self.ps { hit(p) } }
}
object Part {
    val w: W
    val n: Int
}
object Cell {
    val w: W
    init(p: shared Page) { self.w = W(p) }
}
enum E {
    A(W),
    B
}
func same(w: W) -> W { return w }
func fresh() -> W { return W(shared Page()) }
func table(p: shared Page) -> Map[Int, W] {
    var m: Map[Int, W] = Map()
    m.put(1, W(p))
    return m
}
func some(p: shared Page) -> W? { return W(p) }
val GATE = Mutex(0)
'''

# name: the type of `m`, what makes it of the page `p`, what a turn does
WAYS = {
    "val": ("W", "W(p)", "val z = m"),
    "var": ("W", "W(p)", "var z = m"),
    "assigned": ("W", "W(p)", "var z = fresh()\nz = m"),
    "behind a handle": ("Deep", "Deep(p)", "val z = m"),
    "a handle in a list": ("[Many]", "[Many(p)]", "val z = m.copy()"),
    "in an object": ("W", "W(p)", "val z = Part(m, 1)"),
    "in a tuple": ("W", "W(p)", "val z = (m, 1)"),
    "in a list": ("W", "W(p)", "val z = [m]"),
    "pushed": ("W", "W(p)", "var z: [W] = []\nz.push(m)"),
    "returned": ("W", "W(p)", "val z = same(m)"),
    "a part": ("Part", "Part(W(p), 1)", "val z = m"),
    "of a part": ("Part", "Part(W(p), 1)", "val z = m.w"),
    "of a shared object": ("shared Cell", "shared Cell(p)", "val z = m.w"),
    "element": ("[W]", "[W(p)]", "val z = m[0]"),
    "list": ("[W]", "[W(p)]", "val z = m.copy()"),
    "get": ("[W]", "[W(p)]", "val z = m.get(0)"),
    "slice": ("[W]", "[W(p)]", "val z = m[0..1]"),
    "loop": ("[W]", "[W(p)]", "for w in m { val z = w }"),
    "map": ("Map[Int, W]", "table(p)", "val z = m.copy()"),
    "map get": ("Map[Int, W]", "table(p)", "val z = m.get(1)"),
    "map values": ("Map[Int, W]", "table(p)", "val z = m.values()"),
    "filter": ("[W]", "[W(p)]", "val z = m.filter(func(w: W) -> Bool { return true })"),
    "mapped": ("[W]", "[W(p)]", "val z = m.map(func(w: W) -> W { return w })"),
    "map loop": ("Map[Int, W]", "table(p)", "for (k, v) in m { val z = v }"),
    "optional": ("W?", "some(p)", "val z = m"),
    "optional, asked": ("W?", "some(p)", "if m != null { val z = m }"),
    "tuple": ("(W, Int)", "(W(p), 1)", "val z = m"),
    "tuple part": ("(W, Int)", "(W(p), 1)", "val (z, k) = m"),
    "enum": ("E", "E.A(W(p))", "val z = m"),
    "enum payload": ("E", "E.A(W(p))", "match m {\n    E.A(w) -> { val z = w }\n    E.B -> { }\n}"),
}

# What is around the copy, in the place "not called".
AROUND = {
    "a condition that several meet": "if i > 2 {\n%s\n}",
    "one branch or the other": "if i % 2 == 0 {\n%s\n} else {\n%s\n}",
    "defer": "defer {\n%s\n}",
    "while": "var rounds = 0\nwhile rounds < 1 {\n%s\n    rounds += 1\n}",
    "for": "for k in range(2) {\n%s\n}",
    "a lock taken after it": "%s\nGATE.lock().set(1)",
    "a lock after it in a condition": "if i > 2 {\n%s\n}\nGATE.lock().set(1)",
    "a task": "val t = spawn(\"t\") {\n%s\n}\nawait t",
}

# (the block, the way, what is around it)
GAPS = set()

# What is around the loop: %(type)s, %(make)s, %(turn)s.
LOOP = "    for i in range(8) parallel {\n        val q = i\n%(turn)s    }\n"
PLACES = {
    "a local": "func main() {\n    val p = shared Page()\n    val m: %(type)s = %(make)s\n" + LOOP + "}\n",
    "made by a function": "func mk() -> %(type)s {\n    val p = shared Page()\n    return %(make)s\n}\nfunc main() {\n    val m = mk()\n" + LOOP + "}\n",
    "a parameter": "func work(m: %(type)s) {\n" + LOOP + "}\nfunc main() {\n    val p = shared Page()\n    val m: %(type)s = %(make)s\n    work(m)\n}\n",
    "not called": "func work(m: %(type)s) {\n" + LOOP + "}\nfunc main() { }\n",
}
OWN = "func main() {\n    for i in range(8) parallel {\n        val p = shared Page()\n        val m: %(type)s = %(make)s\n%(turn)s    }\n}\n"

MADE = """
import time
func mk(n: Int) -> [W] {
    var l: [W] = []
    for i in range(n) { l.push(fresh()) }
    return l
}
"""

# Loops that are no way of WAYS: the text after HEAD, with `copy` blocks, and
# is it to be refused.
OTHER = {
    "one of two for each turn": (True, """
func main() {
    val m = [W(shared Page()), W(shared Page())]
    for i in range(8) parallel { val z = m[i % 2] }
}
"""),
    "an element for each turn": (False, """
func main() {
    val m = [W(shared Page()), W(shared Page()), W(shared Page()), W(shared Page())]
    for i in range(4) parallel { val z = m[i] }
}
"""),
    "an element for each turn, one page": (True, """
func main() {
    val p = shared Page()
    val m = [W(p), W(p), W(p), W(p)]
    for i in range(4) parallel { val z = m[i] }
}
"""),
    "two locks": (True, """
func main() {
    val m = W(shared Page())
    val other = Mutex(0)
    for i in range(8) parallel {
        val q = i
        if q % 2 == 0 {
            val g = other.lock()
            val z = m
        } else {
            val g = GATE.lock()
            val z = m
        }
    }
}
"""),
    "a lock of main": (False, """
func main() {
    val m = W(shared Page())
    val other = Mutex(0)
    for i in range(8) parallel {
        val q = i
        val g = other.lock()
        val z = m
    }
}
"""),
    "the block takes a lock of the object": (False, """
object Count {
    var n: Int
    val m: Mutex[Int]
    init() {
        self.n = 0
        self.m = Mutex(0)
    }
}
object L {
    val c: shared Count
    init() { self.c = shared Count() }
    copy {
        val g = self.c.m.lock()
        self.c.n += 1
    }
}
func main() {
    val m = L()
    for i in range(8) parallel { val z = m }
}
"""),
    "the page is in a lock": (False, """
object L {
    val c: shared Mutex[Int]
    init() { self.c = shared Mutex(0) }
    copy {
        val g = self.c.lock()
        g.set(g.get() + 1)
    }
}
func main() {
    val m = L()
    for i in range(8) parallel { val z = m }
}
"""),
    # What the program asked before the loop says whether there is anything.
    "without a lock when it is empty": (False, MADE + """
func main() {
    val m = mk(Time.now_ms() % 3)
    val n = m.len()
    for i in range(8) parallel {
        if n == 0 {
            val z = m.copy()
        } else {
            val g = GATE.lock()
            val z = m.copy()
        }
    }
}
"""),
    "without a lock when it is not empty": (True, MADE + """
func main() {
    val m = mk(Time.now_ms() % 3)
    val n = m.len()
    for i in range(8) parallel {
        if n > 0 {
            val z = m.copy()
        } else {
            val g = GATE.lock()
            val z = m.copy()
        }
    }
}
"""),
    "without a lock when it is null": (False, MADE + """
func work(m: W?) {
    val found = m != null
    for i in range(8) parallel {
        if found {
            val g = GATE.lock()
            val z = m
        } else {
            val z = m
        }
    }
}
func main() { }
"""),
    "a count that a loop made": (False, MADE + """
func main() {
    val m = mk(Time.now_ms() % 3)
    var count = 0
    for w in m { count += 1 }
    val n = count
    for i in range(8) parallel {
        if n == 0 {
            val z = m.copy()
        } else {
            val g = GATE.lock()
            val z = m.copy()
        }
    }
}
"""),
    "calculated from the length": (False, MADE + """
func main() {
    val m = mk(Time.now_ms() % 3)
    for i in range(8) parallel {
        if (m.len() + 7) / 8 == 0 { val z = m.copy() }
    }
}
"""),
    "the block writes its own copy": (False, """
object N {
    var n: Int
    init() { self.n = 0 }
    copy { self.n += 1 }
}
func main() {
    val m = N()
    for i in range(8) parallel { val z = m }
}
"""),
    "the block makes a page of its own": (False, """
object N {
    var p: shared Page
    init() { self.p = shared Page() }
    copy {
        self.p = shared Page()
        hit(self.p)
    }
}
func main() {
    val m = N()
    for i in range(8) parallel { val z = m }
}
"""),
    "the value is only read": (False, """
func main() {
    val m = W(shared Page())
    for i in range(8) parallel { val k = m.p.n }
}
"""),
    "a slice for each turn": (False, """
func main() {
    val m = [fresh(), fresh(), fresh(), fresh()]
    for i in range(4) parallel { val z = m[i..i + 1] }
}
"""),
    "a slice for each turn, of a parameter": (False, """
func work(m: [W]) {
    for i in range(4) parallel {
        val z = m[i..i + 1]
    }
}
func main() { }
"""),
    "one slice for all turns": (True, """
func work(m: [W]) {
    for i in range(4) parallel {
        val z = m[0..1]
    }
}
func main() { }
"""),
    "one turn": (False, """
func main() {
    val m = fresh()
    for i in range(1) parallel { val z = m }
}
"""),
    "no turn": (False, """
func main() {
    val m = fresh()
    for i in range(0) parallel { val z = m }
}
"""),
    "null": (False, """
func main() {
    val m: W? = null
    for i in range(8) parallel { val z = m }
}
"""),
    "an empty list": (False, """
func main() {
    val m: [W] = []
    for i in range(8) parallel { val z = m.copy() }
}
"""),
    "the other variant": (False, """
func main() {
    val m = E.B
    for i in range(8) parallel { val z = m }
}
"""),
    "a condition of the copy block that is false": (False, """
object F {
    val p: shared Page
    val on: Bool
    init() {
        self.p = shared Page()
        self.on = false
    }
    copy { if self.on { hit(self.p) } }
}
func main() {
    val m = F()
    for i in range(8) parallel { val z = m }
}
"""),
    "a condition of the drop block that is false": (False, """
object F {
    val p: shared Page
    val on: Bool
    init() {
        self.p = shared Page()
        self.on = false
    }
    drop { if self.on { hit(self.p) } }
}
func main() {
    val m = F()
    for i in range(8) parallel { val z = m }
}
"""),
    "the handle is replaced before the drop block": (False, """
object D {
    var p: shared Page
    init() { self.p = shared Page() }
    drop { hit(self.p) }
}
func main() {
    val m = D()
    for i in range(8) parallel {
        var z = m
        z.p = shared Page()
    }
}
"""),
    "the handle is replaced before the drop block, of a parameter": (False, """
object D {
    var p: shared Page
    init() { self.p = shared Page() }
    drop { hit(self.p) }
}
func work(m: [D]) {
    for i in range(4) parallel {
        var z = m[0]
        z.p = shared Page()
    }
}
func main() { }
"""),
    "another value of the type outside": (False, """
func main() {
    val m = W(shared Page())
    for i in range(8) parallel {
        val o = fresh()
        val z = o
        val k = m.p.n
    }
}
"""),
}

# A block that a setting turns off, for each kind of `m`.
for name, kind, turn in (("list", "[S]", "val z = m.copy()"), ("filter", "[S]", "val z = m.filter(func(s: S) -> Bool { return true })"),
                         ("map", "Map[Int, S]", "val z = m.copy()"), ("values", "Map[Int, S]", "val z = m.values()"),
                         ("map loop", "Map[Int, S]", "for (k, v) in m { val z = v }"), ("optional", "S?", "val z = m")):
    for block in ("copy", "drop"):
        OTHER["a %s block that is off, %s" % (block, name)] = (False, """
val DEBUG = false
object S {
    val p: shared Page
    init() { self.p = shared Page() }
    %s { if DEBUG { hit(self.p) } }
}
func work(m: %s) {
    for i in range(8) parallel {
        %s
    }
}
func main() { }
""" % (block, kind, turn))

# Correct programs, refused for now with the checker on (#4296): what shows that
# no two turns copy the block's object at once is not followed. A build without
# the checker accepts them. Take one off when it is accepted.
REFUSED = {"without a lock when it is empty", "without a lock when it is null", "a count that a loop made",
           "calculated from the length", "a copy block that is off, optional"}


def indent(body, by):
    return "".join(" " * by + line + "\n" for line in body.split("\n"))


def call(args):
    p = subprocess.run(args, capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


def writes(ironc, tmp, block):
    """How often each way runs the block, in one turn."""
    text = HEAD % {"block": block}
    for i, (kind, make, turn) in enumerate(WAYS.values()):
        # (what `drop` does at the end of `m` itself comes after the number)
        text += "func way%d(p: shared Page) -> Int {\n    val m: %s = %s\n    val was = p.n\n    if was >= 0 {\n%s    }\n    return p.n - was\n}\n" % (
            i, kind, make, indent(turn, 8))
    text += "func main() {\n" + "".join('    println("{way%d(shared Page())}")\n' % i for i in range(len(WAYS))) + "}\n"
    path = os.path.join(tmp, block + ".iron")
    with open(path, "w") as f:
        f.write(text)
    code, out = call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if code:
        sys.exit("the ways do not build with `%s`:\n%s" % (block, out[:4000]))
    code, out = call([path + ".out"])
    if code or len(out.split()) != len(WAYS):
        sys.exit("the ways do not run with `%s`:\n%s" % (block, out[-2000:]))
    return dict(zip(WAYS, map(int, out.split())))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    cells, bad = [], []   # name, text, is it to be refused (None: in GAPS), modes
    with tempfile.TemporaryDirectory() as tmp:
        for block in ("copy", "drop"):
            head = HEAD % {"block": block}
            for name, n in writes(ironc, tmp, block).items():
                if n < 1:
                    bad.append("%s, %s: the way does not run the block" % (block, name))
            for name, (kind, make, turn) in WAYS.items():
                def cell(what, frame, body, want, modes=("off", "on", "strict")):
                    text = head + frame % {"type": kind, "make": make, "turn": indent(body, 8)}
                    cells.append(("%s, %s, %s" % (block, name, what), text, want, modes))
                for place, frame in PLACES.items():
                    cell("race, " + place, frame, turn, True)
                    cell("beside, " + place, frame, "GATE.lock().set(1)\n" + turn, True)
                for around, body in AROUND.items():
                    cell(around, PLACES["not called"], body.replace("%s", turn), None if (block, name, around) in GAPS else True)
                cell("own", OWN, turn, False, ("off",))
                if name != "pushed" and name != "returned":   # (E0379 since #2216: what a call may write)
                    cell("held", PLACES["a local"], "{\n    val g = GATE.lock()\n" + indent(turn, 4) + "}", False)
                    cell("once", PLACES["a local"], "if i == 3 {\n" + indent(turn, 4) + "}", False)
        for name, (want, text) in OTHER.items():
            cells.append((name, HEAD % {"block": "copy"} + text, want, ("off", "on", "strict")))

        def one(at):
            name, text, want, modes = cells[at]
            path = os.path.join(tmp, "c%d.iron" % at)
            with open(path, "w") as f:
                f.write(text)
            for mode in modes:
                code, out = call([ironc, "check", "--borrow-check=" + mode, path])
                codes = set(re.findall(r"error\[(E\d+)\]", out))
                if name in REFUSED and mode != "off":
                    if not code:
                        return "%s, %s: in REFUSED and accepted: take it off" % (mode, name)
                    if codes == {"E0379"}:
                        continue
                if want is None and code:
                    return "%s, %s: in GAPS and refused: take it off" % (mode, name)
                if want and not codes:
                    return "%s, %s: a race is accepted" % (mode, name)
                if (want and not codes <= {"E0379", "E0380"}) or (not want and code):
                    return "%s, %s: %s: %s" % (mode, name, "another error" if want else "a correct program is refused", out[:600])
            return None

        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad += [b for b in ex.map(one, range(len(cells))) if b]
    for b in bad:
        print(b)
    print("turn_outer_handle_matrix %s: %d ways, %d loops, %d correct ones refused for now (#4296), %d wrong"
          % ("FAILED" if bad else "OK", len(WAYS), len(cells), len(REFUSED), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
