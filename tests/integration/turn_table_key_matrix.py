#!/usr/bin/env python3
"""Tables of objects in the turns of a parallel `for`, every build (#4115).

A build without the checker follows what a turn does with a map or a set by
value: the order of its entries, the keys that a `copy` block made equal, an
object that a turn puts into a table all of them have. Each program is written
for `--borrow-check=off` and is one of

    race    two turns write one page: refused with E0380
    own     each turn writes a page of its own, or none: accepted

Which one it is says the program itself: the turns run one after the other,
and tell the pages that each writes. That is held against the table here.

Usage: turn_table_key_matrix.py IRONC [--jobs N] [--part K/N] [--no-run]
"""
import argparse
import concurrent.futures
import os
import re
import sys
import tempfile

import turn_copy_value_matrix as value

PAGES = 40
HEAD = """object Page {
    var n: Int
    init() { self.n = 0 }
}
val pages = [%s]
func hit(p: shared Page) { p.n += 1 }
func ev(n: Int) { hit(pages[n]) }
val GATE = Mutex(0)
val L = Mutex(0)
""" % ", ".join(["shared Page()"] * PAGES)

SAME = "return self.k == o.k"
ASKS = "return o.hash() == self.hash()"
QUIET = "copy { }"
PAGE = "copy { ev(self.k) }"
SET = "var m: Set[K] = Set()\n"
MAP = "var m: Map[K, Int] = Map()\n"


def key(copy, equals=SAME, page=None):
    """The type K: its `copy` block, and a handle to a page."""
    return """object K impl Hashable {
    var k: Int
%s    init(k: Int) {
        self.k = k
%s    }
    %s
    pure func hash() -> Int { return self.k }
    pure func equals(o: Hashable) -> Bool {
        if o is K { %s }
        return false
    }
}
""" % ("    val p: shared Page\n" if page else "", "        self.p = %s\n" % page if page else "", copy, equals)


COUNTS = """object V {
    var g: Int
    init() { self.g = 0 }
    copy { self.g += 1 }
}
"""


def keys(count, table="m", first=1):
    return "".join("%s.add(K(%d))\n" % (table, k + first) for k in range(count))


def pairs(count):
    return "".join("m.put(K(%d), 7)\n" % (k + 1) for k in range(count))


def locked(name, body, gives=""):
    return "func %s(i: Int)%s {\n    val g = L.lock()\n    %s\n}\n" % (name, gives and " -> " + gives, body)


def table():
    """name: (race, declarations, what `main` does before the loop, the turn)"""
    out = {}

    def both(name, top, before, turn):
        """`$` is the page: one for all turns, or the turn's own."""
        out[name] = (True, top, before, turn.replace("$", "0"))
        out[name + ", own"] = (False, top, before, turn.replace("$", "i"))

    copied = "val z = m.copy()"
    for n in (1, 2, 3, 4, 6):
        # The order of the entries: a question for two and three of them.
        out["%d keys copied" % n] = (True, key(PAGE), SET + keys(n), copied)
        out["%d keys copied, silent" % n] = (False, key("copy { if self.k > 90 { ev(self.k) } }"), SET + keys(n), copied)
        out["%d keys, one page" % n] = (True, key("copy { ev(3) }"), SET + keys(n), copied)
        out["%d keys, one of them writes" % n] = (True, key("copy { if self.k == 1 { ev(5) } }"), SET + keys(n), copied)
        out["%d keys in two sets" % n] = (True, key(PAGE), SET + keys(n) + "var q: Set[K] = Set()\n" + keys(n, "q"), copied + "\nval y = q.copy()")
        out["%d keys of the turn" % n] = (True, key(PAGE), "", SET + keys(n) + copied)
        out["%d keys, a loop" % n] = (True, key(PAGE), MAP + pairs(n), "for (k, v) in m { val q = v }")
    for n in (1, 2, 3, 4):
        out["%d keys of the turn, own" % n] = (False, key(PAGE), "", SET + "".join("m.add(K(i * 4 + %d))\n" % k for k in range(n)) + copied)
    for n in (100, 300):
        # `main` fills it in many rounds, and makes something in each.
        for what, made in (("list", "    val q = [r, r + 1]\n"), ("object", "    val q = K(r)\n    val w = q.k\n")):
            for own in (False, True):
                block = "copy { if self.k == 9 { ev(3) } }" if own else "copy { ev(3) }"
                out["%d rounds, %s%s" % (n, what, ", own" if own else "")] = (not own, key(block), SET + "for r in range(%d) {\n%s    m.add(K(r %% 5))\n}" % (n, made), copied)
        out["%d rounds, lists in it" % n] = (True, key("copy { ev(3) }"), "var m: Map[K, [Int]] = Map()\nfor r in range(%d) { m.put(K(r %% 7), [r, r]) }" % n, copied)
        out["%d values" % n] = (True, key("copy { ev(3) }"), "var m: Map[Int, K] = Map()\nfor r in range(%d) { m.put(r, K(r)) }" % n, copied)
        out["%d values, silent" % n] = (False, key("copy { if self.k == %d { ev(3) } }" % n), "var m: Map[Int, K] = Map()\nfor r in range(%d) { m.put(r, K(r)) }" % n, copied)
    for n in (2, 3, 5, 17, 30):
        # Keys that the blocks made equal are one entry of the copy.
        for where, before, turn in (("", SET + keys(n), ""), (" of the turn", "", SET + keys(n))):
            both("%d keys made equal%s" % (n, where), key("copy { self.k = 1 }"), before, turn + copied + "\nif z.len() == 1 { ev($) }")
            both("%d keys changed%s" % (n, where), key("copy { self.k += 100 }"), before, turn + copied + "\nif z.len() == %d { ev($) }" % n)
            both("%d keys made two%s" % (n, where), key("copy { self.k = self.k %% 2 }" % ()), before, turn + copied + "\nif z.len() == 2 { ev($) }")
        out["%d keys made equal, not one" % n] = (False, key("copy { self.k = 1 }"), SET + keys(n), copied + "\nif z.len() != 1 { ev(0) }")
        both("%d keys made equal, has" % n, key("copy { self.k = 1 }"), SET + keys(n), copied + "\nif z.has(K(1)) { ev($) }")
        out["%d keys made equal, has another" % n] = (False, key("copy { self.k = 1 }"), SET + keys(n), copied + "\nif z.has(K(2)) { ev(0) }")
        both("%d keys made equal, get" % n, key("copy { self.k = 1 }"), MAP + pairs(n), copied + "\nif z.get(K(1)) == 7 { ev($) }")
    # Which value stays is up to the order: nothing is said of it.
    out["values of keys made equal"] = (None, key("copy { self.k = 1 }"), MAP + "m.put(K(1), 1)\nm.put(K(2), 2)", copied + "\nif z.get(K(1)) == 1 { ev(0) } else { ev(1) }")

    # A key that a turn puts into a table that the others have too.
    top = key(QUIET) + "var SS: Set[K] = Set()\nvar MM: Map[K, Int] = Map()\nval LS = Mutex(Set[K]())\nval LM = Mutex(Map[K, Int]())\n"
    into = "if i >= 0 {\n    val g = LS.lock()\n    var h = g.get()\n    h.add(K(1))\n    g.set(h.take())\n}\n"
    for name, body, gives, turn in (
            ("add", "SS.add(K(1))", "", "ev($)"),
            ("put", "MM.put(K(1), 1)", "", "ev($)"),
            ("add, has", "SS.add(K(1))\n    return SS.has(K(1))", "Bool", "if h { ev($) }"),
            ("add, has not", "SS.add(K(1))\n    return SS.has(K(2))", "Bool", "if not h { ev($) }"),
            ("add, len", "SS.add(K(1))\n    return SS.len()", "Int", "if h == 1 { ev($) }"),
            ("add two, len", "SS.add(K(1))\n    SS.add(K(2))\n    return SS.len()", "Int", "if h == 2 { ev($) }"),
            ("put, get", "MM.put(K(1), 5)\n    return MM.get(K(1))", "Int", "if h == 5 { ev($) }"),
            ("put, len", "MM.put(K(1), i)\n    return MM.len()", "Int", "if h == 1 { ev($) }"),
            ("add, remove", "SS.add(K(1))\n    SS.remove(K(1))\n    return SS.len()", "Int", "if h == 0 { ev($) }")):
        both("shared: " + name, top + locked("under", body, gives), "", ("val h = " if gives else "") + "under(i)\n" + turn)
    both("mutex: add", top, "", into + "ev($)")
    both("mutex: has", top, "", into + "if LS.lock().get().has(K(1)) { ev($) }")
    both("mutex: len", top, "", into + "if LS.lock().get().len() == 1 { ev($) }")
    both("mutex: get", top, "", into.replace("LS", "LM").replace("add(K(1))", "put(K(1), 3)") + "if LM.lock().get().get(K(1)) == 3 { ev($) }")

    # A key with a handle to a page of a global.
    for n in (1, 2, 3, 5):
        out["%d keys with a handle" % n] = (True, key("copy { hit(self.p) }", page="pages[0]"), SET + keys(n), copied)
        out["%d keys with handles" % n] = (True, key("copy { hit(self.p) }", page="pages[k]"), SET + keys(n), copied)
        out["%d keys with a handle, silent" % n] = (False, key("copy { if self.k > 90 { hit(self.p) } }", page="pages[0]"), SET + keys(n), copied)

    # `equals` asks the other key through the interface.
    both("equals by hash", key("copy { self.k += 1 }", ASKS), SET + "m.add(K(1))\nm.add(K(5))", copied + "\nif z.has(K(2)) { ev($) }")
    out["equals by hash, not there"] = (False, key("copy { self.k += 1 }", ASKS), SET + "m.add(K(1))\nm.add(K(5))", copied + "\nif z.has(K(1)) { ev(0) }")
    both("equals by hash, of the turn", key("copy { self.k += 1 }", ASKS), "", SET + "m.add(K(1))\n" + copied + "\nif z.has(K(2)) { ev($) }")

    # Values that count their own copies.
    for n in (1, 2, 3, 5):
        fill = "var m: Map[Int, V] = Map()\n" + "".join("m.put(%d, V())\n" % k for k in range(n))
        for name, turn in (("values()", "for v in m.values() { if v.g == 1 { ev($) } }"), ("values() with a name", "val q = m.values()\nfor v in q { if v.g == 1 { ev($) } }"),
                           ("pairs", "for (k, v) in m { if v.g == 1 { ev($) } }"), ("get", "val v = m.get(0)\nif v.g == 1 { ev($) }")):
            both("%d values that count, %s" % (n, name), COUNTS, fill, turn)
            out["%d values that count, %s, another count" % (n, name)] = (False, COUNTS, fill, turn.replace("== 1", "!= 1").replace("$", "0"))
    return out


def program(top, before, turn):
    return HEAD + top + "func main() {\n" + value.indent(before, 4) + "    for i in range(8) parallel {\n        for r in range(20000) {\n            GATE.lock().set(1)\n" + \
        value.indent(turn, 12) + "        }\n    }\n    var t = 0\n    for p in pages { t += p.n }\n    println(\"{t}\")\n}\n"


def one_by_one(text):
    """The same, where the turns run in their order and tell their pages."""
    text = text.replace("func hit(p: shared Page) { p.n += 1 }", "var TURN = 0\nfunc hit(p: shared Page) {\n    p.n += 1\n    for n in range(%d) { if pages[n] == p { println(\"@{TURN} {n}\") } }\n}" % PAGES)
    return text.replace("range(20000)", "range(2)").replace("for i in range(8) parallel {", "for i in range(8) {\n        TURN = i")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--part", default="1/1")
    ap.add_argument("--no-run", action="store_true", help="believe the table")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split("/"))
    cells = list(table().items())[part - 1::parts]

    def one(at):
        name, (race, top, before, turn) = cells[at]
        text, path = program(top, before, turn), os.path.join(tmp, "c%d.iron" % at)
        is_refused, out = value.refused(ironc, path, text)
        if is_refused is None:
            return name, "another error: " + out[:600]
        if race is not None and is_refused != race:
            return name, "refused:\n" + out[:600] if is_refused else "two turns write one page, and that is accepted"
        if race is None and is_refused:
            return name, "nothing says that, and it is refused"
        if a.no_run or race is None:
            return None
        with open(path, "w") as f:
            f.write(one_by_one(text))
        code, out = value.call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
        if code:
            return name, "it does not build one by one: " + out[:600]
        code, out = value.call([path + ".out"])
        turns = {}
        for t, page in re.findall(r"^@(\d+) (\d+)$", out, re.M):
            turns.setdefault(page, set()).add(t)
        meets = any(len(t) > 1 for t in turns.values())
        return None if code == 0 and meets == race else (name, "the program says %s: %s" % ("race" if meets else "own", out[-300:]))

    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        bad = [b for b in ex.map(one, range(len(cells))) if b]
    for name, why in bad:
        print("%s: %s" % (name, why))
    races = sum(1 for c in cells if c[1][0])
    print("turn_table_key_matrix %s: %d races, %d without one, %d wrong" % ("FAILED" if bad else "OK", races, len(cells) - races, len(bad)))
    return 1 if bad or races * parts < 100 else 0


if __name__ == "__main__":
    sys.exit(main())
