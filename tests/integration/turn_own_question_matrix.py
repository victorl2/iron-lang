#!/usr/bin/env python3
"""Turns that ask about an element of their own, or about a number that was
calculated before the loop, and then copy one value for all turns (#4173).

`for x in m parallel { if x.id == 1 { val c = b } }`: turn 0 asks for one number
and turn 1 for another, and both may be 1. Then two turns run the `copy` block of
`b` at once, which writes a page that both have a handle to. Every loop is checked
with the borrow checker off, with each block of BLOCKS, as

    race       two turns can come to the copy: refused with E0379
    right      no two can, whatever a caller gives, or with what the one caller
               is known to give: accepted

OWN has each question about an element, with elements for which two turns come to
the copy and others for which one does, and with a list of which nothing is known.
NAMED has numbers with a name before the loop, and ranges that say something about
what the turns ask. GAPS are races that are accepted. Take a line off with the fix.

Usage: turn_own_question_matrix.py IRONC [--jobs N]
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
val GATE = Mutex(0)
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    %s
}
'''
BLOCKS = {
    "copy": "copy { self.p.n += 1 }",
    "copy long": "copy { for k in range(200000) { self.p.n = (self.p.n * 3 + 1) % 1000003 } }",
    "copy asks": "copy { if self.p.n >= 0 { self.p.n += 1 } }",
    "drop": "drop { self.p.n += 1 }",
}

# The type of the elements, the question, elements for which two turns come to the
# copy, and elements for which one does.
KIND = "enum Kind {\n    A,\n    B\n}\n"
ITEM = "object Item {\n    val at: %s\n    init(at: %s) { self.at = at }\n}\n"
OWN = {
    "number": ("Int", "", "{x} == 1", "[1, 1, 1]", "[0, 1, 2]"),
    "less": ("Int", "", "{x} < n", "[1, 9, 2]", "[1, 9, 8]"),
    "calculated": ("Int", "", "{x} * 2 + 1 == 7", "[3, 4, 3]", "[3, 4, 2]"),
    "rest": ("Int", "", "{x} % 2 == 1", "[2, 1, 5]", "[2, 1, 4]"),
    "flag": ("Bool", "", "{x}", "[true, false, true]", "[true, false, false]"),
    "not flag": ("Bool", "", "not {x}", "[false, false, true]", "[true, true, false]"),
    "string": ("String", "", "{x} == \"a\"", "[\"a\", \"b\", \"a\"]", "[\"a\", \"b\", \"c\"]"),
    "field": ("Item", ITEM % ("Int", "Int"), "{x}.at == 1", "[Item(1), Item(0), Item(1)]", "[Item(1), Item(0), Item(2)]"),
    "field string": ("Item", ITEM % ("String", "String"), "{x}.at == \"a\"", "[Item(\"a\"), Item(\"a\")]", "[Item(\"a\"), Item(\"b\")]"),
    "null": ("Item", ITEM % ("Int?", "Int?"), "{x}.at != null", "[Item(1), Item(null), Item(2)]", "[Item(1), Item(null), Item(null)]"),
    "two": ("Int", "", "{x} > 1 and {x} < 4", "[2, 9, 3]", "[2, 9, 0]"),
}
WALKS = {"x in m": "x", "i in range(m.len())": "m[i]"}
OWN_LOOP = '''%sfunc work(m: [%s], b: W, n: Int) {
    for %s parallel {
        if %s { %s }
    }
}
func load(k: Int, m: [%s]) -> [%s] {
    var l: [%s] = []
    for i in range(k) { l.push(m[i %% m.len()]) }
    return l
}
func main() {
    val b = W(shared Page())
%s
}
'''
COPY = "val c = b"
HELD = "val g = GATE.lock()\n            val c = b"
FILL = "    val m: [%s] = %s\n"
KNOWN = FILL + "    work(m, b, 4)"
UNKNOWN = FILL + "    work(load(Time.now_ms() %% 9, m), b, 4)"
AGAIN = FILL + "    work(m, b, 4)\n    work(load(Time.now_ms() %% 9, m), b, 4)"

# What is before the loop, its range, the turn, and whether two turns come to the copy.
NAMED = [
    ("val a = n * 2", "8", "if a > i { @ }", True), ("val a = n / 2", "8", "if a > i { @ }", True),
    ("val a = n % 3", "8", "if a > i { @ }", True), ("val a = n % 3", "8", "if a > i + 1 { @ }", False),
    ("val a = n + 3", "8", "if a > i { @ }", True), ("val a = 9 - n", "8", "if a > i { @ }", True),
    ("val a = n * 2", "8", "if a == i { @ }", False), ("val a = n * 2; val z = a + 1", "8", "if z > i { @ }", True),
    ("", "8", "if n * 2 > i { @ }", True), ("", "8", "if n % 3 > i { @ }", True), ("", "8", "if n % 3 == i { @ }", False),
    ("val a = m.len() / 2", "8", "if a > i { @ }", True), ("val a = m.len() - 1", "8", "if a == i { @ }", False),
    ("val a = n * 2; println(\"{a}\")", "8", "if a > i { @ }", True),
    ("val a = n * 2; if a > 1 { return }", "8", "if a > i { @ }", False), ("val a = n * 2; if n > 0 { return }", "8", "if a > i { @ }", False),
    ("val a = n * 2", "2", "if i == 0 { if a == 4 { @ } } else { if n == 1 { @ } }", False),
    ("val a = n * 2", "2", "if i == 0 { if a == 4 { @ } } else { if n == 2 { @ } }", True),
    # The range says how many turns there are.
    ("val last = n - 1", "last", "if n == 2 { @ }", False), ("val last = n - 1", "last", "if n == 3 { @ }", True),
    ("val w = n", "w", "if n == 1 { @ }", False), ("val w = n", "w", "if n == 2 { @ }", True),
    ("", "n", "if n + 1 < 3 { @ }", False), ("", "n", "if n + 1 < 4 { @ }", True),
    ("val h = n / 2", "h", "if n == 3 { @ }", False), ("val h = n / 2", "h", "if n == 4 { @ }", True),
    ("", "n / 2", "if n < 4 { @ }", False), ("", "n / 2", "if n < 5 { @ }", True),
    ("", "n * 2", "if n < 1 { @ }", False), ("", "n * 2", "if n < 2 { @ }", True),
]
NAMED_LOOP = '''func work(m: [Int], n: Int, b: W) {
%s    for i in range(%s) parallel {
        %s
    }
}
func main() {
    var m: [Int] = []
    for i in range(Time.now_ms() %% 9) { m.push(i) }
    work(m, Time.now_ms() %% 11, W(shared Page()))
}
'''

# Two parameters: any two numbers, or two that the caller made of one.
TOGETHER = "func work(f: Bool, g: Bool, b: W) {\n    for i in range(2) parallel {\n        if i == 0 { if f { val c = b } } else { if g { val c = b } }\n    }\n}\n"
WHOLE = {
    "two flags of one": (TOGETHER + "func main() {\n    val f = Time.now_ms() % 2 == 0\n    work(f, not f, W(shared Page()))\n}\n", False),
    "two flags": (TOGETHER + "func main() { work(Time.now_ms() % 2 == 0, Time.now_ms() % 3 == 0, W(shared Page())) }\n", True),
    "a number that changed": ("func work(n: Int, b: W) {\n    var a = n * 2\n    a += 1\n    for i in range(8) parallel {\n        if a > i { val c = b }\n    }\n}\n"
                              "func main() { work(Time.now_ms() % 9, W(shared Page())) }\n", True),
}
MAIN = "func main() {\n%s}\n"
SPLIT = "func work(n: Int, k: Int, b: W) {\n    for i in range(2) parallel {\n        if i == 0 { if n > 3 { val c = b } } else { if k < 2 { val c = b } }\n    }\n}\n"
for named, before, call, race in (
        ("two numbers", "", "work(Time.now_ms() % 9, Time.now_ms() % 9, W(shared Page()))", True),
        ("one number twice", "    val n = Time.now_ms() % 9\n", "work(n, n, W(shared Page()))", False),
        ("a number that was given another", "    val n = Time.now_ms() % 9\n    var k = 0\n    k = n\n", "work(n, k, W(shared Page()))", False),
        ("a guard in the caller", "    val n = Time.now_ms() % 9\n    val k = Time.now_ms() % 9\n", "if k >= n { work(n, k, W(shared Page())) }", False),
        ("a function value", "    val f = work\n    val n = Time.now_ms() % 9\n", "f(n, n, W(shared Page()))", False)):
    WHOLE[named] = (SPLIT + MAIN % (before + "    " + call + "\n"), race)
WHOLE["through another function"] = (SPLIT + "func mid(n: Int, k: Int, b: W) { work(n, k, b) }\n" + MAIN % "    val n = Time.now_ms() % 9\n    mid(n, n, W(shared Page()))\n", False)
SPAN = ("object Span {\n    val low: Int\n    val high: Int\n    init(n: Int) {\n        self.low = n\n        self.high = n + 1\n    }\n}\n"
        "func work(s: Span, b: W) {\n    for i in range(2) parallel {\n        if i == 0 { if s.low > 3 { val c = b } } else { if s.high < 2 { val c = b } }\n    }\n}\n")
WHOLE["two fields of one object"] = (SPAN + MAIN % "    work(Span(Time.now_ms() % 9), W(shared Page()))\n", False)
# What a seed is multiplied to for a hash wraps, and the one below is less than none for the seed 2.
for named, how, ask, race in (("a product that wraps", "seed * 6364136223846793005", "if seed > 0 { if h < 0 { val c = b } }", True),
                              ("a sum that wraps", "seed + 9223372036854775807", "if seed > 5 { if h < 0 { val c = b } }", True)):
    WHOLE[named] = ("func work(seed: Int, b: W) {\n    val h = %s\n    for i in range(8) parallel {\n        %s\n    }\n}\n" % (how, ask) +
                    MAIN % "    work(Time.now_ms() % 1 + 2, W(shared Page()))\n", race)
# Elements that `main` gives, each an id of its own: the names of the functions are those of others too.
IDS = "    var m: [Int] = []\n    for i in range(8) { m.push(i) }\n"
ASK = "for x in m parallel {\n        if x == 1 { val c = b }\n    }\n"
WHOLE["ids, through a function"] = ("func count(m: [Int], b: W) {\n    " + ASK + "}\nfunc mid(m: [Int], b: W) { count(m, b) }\n" + MAIN % (IDS + "    mid(m, W(shared Page()))\n"), False)
WHOLE["ids, in a method"] = ("object Farm {\n    val k: Int\n    func work(m: [Int], b: W) {\n    " + ASK + "    }\n}\n" + MAIN % (IDS + "    var f = Farm(1)\n    f.work(m, W(shared Page()))\n"), False)
WHOLE["ids, of objects in main"] = (ITEM % ("Int", "Int") + "func load(n: Int) -> [Item] {\n    var l: [Item] = []\n    for i in range(n) { l.push(Item(i)) }\n    return l\n}\n" +
                                    MAIN % ("    val b = W(shared Page())\n    val m = load(5)\n    " + ASK.replace("x ==", "x.at ==")), False)
GAPS = {"a number that changed"}  # #4187


def cases():
    for block in BLOCKS:
        for name, (elem, types, asks, two, one) in OWN.items():
            for walk, x in WALKS.items():
                for how, main, elems, race in (("two", KNOWN, two, True), ("one", KNOWN, one, False), ("unknown", UNKNOWN, two, True),
                                               ("again", AGAIN, one.replace("]", ", " + two[1:]), True)):
                    for held in (False, True):
                        yield "own %s, %s, %s, %s%s" % (name, walk, how, block, " in a lock" if held else ""), HEAD % BLOCKS[block] + OWN_LOOP % (
                            types, elem, walk, asks.replace("{x}", x), HELD if held else COPY, elem, elem, elem, main % (elem, elems)), race and not held
        for before, turns, body, race in NAMED:
            lines = "".join("    %s\n" % l.strip() for l in before.split(";") if l)
            yield "named %s; range(%s) %s, %s" % (before, turns, body, block), HEAD % BLOCKS[block] + NAMED_LOOP % (lines, turns, body.replace("@", COPY)), race
        for name, (body, race) in WHOLE.items():
            yield "%s, %s" % (name, block), HEAD % BLOCKS[block] + body, race


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory() as tmp:
        def one(item):
            at, (name, source, race) = item
            path = os.path.join(tmp, "%d.iron" % at)
            with open(path, "w") as f:
                f.write(source)
            p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
            codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
            if (p.returncode != 0) != bool(codes) or not codes <= {"E0379"}:
                return "%s: %s" % (name, (p.stdout + p.stderr)[:600])
            gap = name.rsplit(", ", 1)[0] in GAPS
            if bool(codes) != (race and not gap):
                return "%s: %s\n%s" % (name, "refused" if codes else "accepted" if not gap else "a gap that is closed", source)
            return None
        all_of = list(cases())
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(one, enumerate(all_of)) if b]
    for b in bad:
        print(b)
    print("turn_own_question_matrix %s: %d loops, %d wrong" % ("FAILED" if bad else "OK", len(all_of), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
