#!/usr/bin/env python3
"""The other elements of a list a map holds, in a parallel `for` (#2575).

A turn may write its own element of a list, and the body may then use the
list in no way that reaches another turn's element (E0208, manual 7.4). The
list may lie in a map: `m.get(k)[i]`. This test writes every pair of a write
of the own element and another use of the list, once for each way the list is
held, and compares the verdict with the one the rule gives. The two holders
that have no map in them are the oracle: the rule has read those since #2215,
so a cell that is wrong for them is a mistake of this table.

Each cell is a function of its own, so one check of the compiler gives the
verdicts of a whole holder. A refused cell must be E0208 on the line of the
use and nowhere else, in every mode; an accepted one must have no error.

Usage: turn_map_matrix.py IRONC [--keep DIR]

The holders do not write everything a body may say: EXTRA has the shapes that
are one program each (the keys of the map, a loop over it around the parallel
one, keys told apart by a literal or by the loop variable, a lambda, a task,
a second parallel `for`, a global, a `shared` handle, one value under two
names of a function, turns that run one at a time).
"""
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = """\
nocopy object Acc {
    var n: Int
    init(n: Int) { self.n = n }
    func add(k: Int) { self.n += k }
    readonly func twice() -> Int { return self.n * 2 }
}
nocopy object Pair {
    var xs: [Acc]
    var ys: [Acc]
    init() {
        self.xs = row()
        self.ys = row()
    }
}
nocopy object Book {
    var m: Map[Int, [Acc]]
    var g: [[Acc]]
    var other: [Acc]
    init() {
        self.m = Map[Int, [Acc]]()
        self.m.put(0, row())
        self.m.put(1, row())
        self.g = []
        self.g.push(row())
        self.other = row()
    }
}
func row() -> [Acc] {
    var r: [Acc] = []
    for j in range(8) { r.push(Acc(j)) }
    return r.take()
}
func sum(xs: [Acc]) -> Int {
    var t = 0
    for i in range(xs.len()) { t += xs[i].n }
    return t
}
func bump(var a: Acc) { a.n += 1 }
"""

INTS = ("var m = Map[Int, [Acc]]()", "m.put(0, row())", "m.put(1, row())")
# name: (declarations, the list, the same list of another key or index, the
# whole that holds the list, reads of the holder that touch no element)
HOLDERS = {
    "list": (("var g: [[Acc]] = []", "g.push(row())", "g.push(row())"),
             "g[0]", "g[1]", "g", ["g.len()"]),
    "list_get": (("var g: [[Acc]] = []", "g.push(row())", "g.push(row())"),
                 "g.get(0)", "g.get(1)", "g", ["g.len()"]),
    "map": (INTS, "m.get(0)", "m.get(1)", "m",
            ["m.len()", "m.keys().len()", "count(m.has(1))", "count(m.has(i))"]),
    "map_text": (("var m = Map[String, [Acc]]()", 'm.put("a", row())', 'm.put("b", row())'),
                 'm.get("a")', 'm.get("b")', "m", ["m.len()", 'count(m.has("b"))']),
    "map_field": (("var b = Book()",), "b.m.get(0)", "b.m.get(1)", "b.m",
                  ["b.m.len()", "b.other[0].n", "b.other.len()", "b.g[0][0].n"]),
    "map_of_lists": (("var m = Map[Int, [[Acc]]]()", "var g: [[Acc]] = []", "g.push(row())",
                      "g.push(row())", "m.put(0, g.take())"),
                     "m.get(0)[0]", "m.get(0)[1]", "m", ["m.len()", "m.get(0).len()"]),
    "list_of_maps": (("var g: [Map[Int, [Acc]]] = []", "var m = Map[Int, [Acc]]()",
                      "m.put(0, row())", "m.put(1, row())", "g.push(m.take())"),
                     "g[0].get(0)", "g[0].get(1)", "g", ["g.len()", "g[0].len()", "count(g[0].has(1))"]),
    "map_of_objects": (("var m = Map[Int, Pair]()", "m.put(0, Pair())", "m.put(1, Pair())"),
                       "m.get(0).xs", "m.get(0).ys", "m", ["m.len()", "m.get(1).xs[0].n"]),
    "map_of_maps": (("var m = Map[Int, Map[Int, [Acc]]]()", "var n = Map[Int, [Acc]]()",
                     "n.put(0, row())", "n.put(1, row())", "m.put(0, n.take())"),
                    "m.get(0).get(0)", "m.get(0).get(1)", "m",
                    ["m.len()", "m.get(0).len()", "count(m.get(0).has(0))"]),
}
WRITES = {
    "method": "{L}[i].add(1)",
    "method_get": "{L}.get(i).add(1)",
    "replace": "{L}[i] = Acc(3)",
    "var_argument": "bump({L}[i])",
}
# (the use, is it refused)
USES = [
    ("out[i] = {L}[(i + 1) % 8].n", True),
    ("out[i] = {L}.get((i + 1) % 8).n", True),
    ("out[i] = {L}[0].twice()", True),
    ("if {L}[7].n > 3 {{ out[i] = 1 }}", True),
    ("out[i] = sum({L})", True),
    ("for a in {L} {{ out[i] += a.n }}", True),
    ("out[i] = {L}.view()[0].n", True),
    ("defer show({L}[0].n)", True),
    ("out[i] = {L}[i].n", False),
    ("out[i] = {L}.get(i).twice()", False),
    ("out[i] = {L}.len()", False),
    ("out[i] = {O}[0].n", False),
    ("out[i] = sum({O})", False),
    ("for a in {O} {{ out[i] += a.n }}", False),
    ("out[i] = apart[0].n", False),
]

EXTRA_PRELUDE = """\
interface Meter {
    readonly func count() -> Int
    func hit()
}
object Tick impl Meter {
    var t: Int
    init() { self.t = 0 }
    readonly func count() -> Int { return self.t }
    func hit() { self.t += 1 }
}
func meters() -> [Meter] { return [Tick(), Tick(), Tick(), Tick(), Tick(), Tick(), Tick(), Tick()] }
object Desk {
    var m: Map[Int, [Meter]]
    var s: Map[String, [Meter]]
    var out: [Int]
    init() {
        self.m = Map[Int, [Meter]]()
        self.m.put(0, meters())
        self.m.put(1, meters())
        self.s = Map[String, [Meter]]()
        self.s.put("a", meters())
        self.s.put("b", meters())
        self.out = [0, 0, 0, 0, 0, 0, 0, 0]
    }
    func same_key(o: Desk) {
        for i in range(8) parallel {
            self.m.get(0)[i].hit()
            self.out[i] = o.m.get(0)[0].count()
        }
    }
    func other_key(o: Desk) {
        for i in range(8) parallel {
            self.m.get(0)[i].hit()
            self.out[i] = o.m.get(1)[0].count()
        }
    }
    func same_text(o: Desk) {
        for i in range(8) parallel {
            self.s.get("a")[i].hit()
            self.out[i] = o.s.get("a")[0].count()
        }
    }
    func other_text(o: Desk) {
        for i in range(8) parallel {
            self.s.get("a")[i].hit()
            self.out[i] = o.s.get("b")[0].count()
        }
    }
    func table(o: Desk) {
        for i in range(8) parallel {
            self.m.get(0)[i].hit()
            self.out[i] = o.m.len()
        }
    }
}
func table() -> Map[Int, [Acc]] {
    var m = Map[Int, [Acc]]()
    for k in range(8) { m.put(k, row()) }
    m.put(-1, row())
    return m.take()
}
func texts() -> Map[String, [Acc]] {
    var m = Map[String, [Acc]]()
    m.put("a", row())
    m.put("b", row())
    return m.take()
}
func length(s: String) -> Int { return s.len() }
var G = table()
"""
INT, TEXT = "var m = table()", "var m = texts()"
METERS = "var m = Map[Int, [Meter]]()"
FOR = "for i in range(8) parallel {"
# The statements of a function; a line that ends in `// E` is E0208.
EXTRA = {
    "pair_key": [INT, "for (k, v) in m {", FOR, "m.get(k)[i].add(k)", "}", "}"],
    "pair_text_key": [TEXT, "for (k, v) in m {", FOR, 'm.get("a")[i].add(length(k))', "m.get(k)[i].add(1)",
                      "}", "}"],
    "pair_value": [TEXT, "for (k, v) in m {", FOR, 'm.get("a")[i].add(v[i].n + v.len())',
                   'm.get("a")[i].add(v[0].n) // E', "}", "}"],
    "pair_in_body": [TEXT, FOR, 'm.get("a")[i].add(1)', "for (k, v) in m { // E", "println(k)", "}", "}"],
    "keys_around": [TEXT, "for k in m.keys() {", FOR, "m.get(k)[i].add(length(k) + m.len())",
                    "m.get(k)[i].add(m.get(k)[0].n) // E", "}", "}"],
    "keys_in_body": [TEXT, FOR, "for k in m.keys() {", 'm.get("a")[i].add(length(k))', "}", "}"],
    "key_of_turn": [INT, FOR, "m.get(i)[i].add(m.get(i)[0].n)",
                    "m.get(i)[i].add(m.get((i + 1) % 8)[0].n) // E", "m.get(i)[i].add(m.get(0)[0].n) // E", "}"],
    "key_of_turn_alone": [INT, FOR, "m.get(i)[0].add(1) // E", "}"],
    "keys_unknown": [INT, "val a = 0", "val b = 0", FOR, "m.get(a)[i].add(m.get(b)[0].n) // E", "}"],
    "keys_below_zero": [INT, FOR, "m.get(0)[i].add(m.get(-1)[0].n)", "m.get(0)[i].add(m.get(-0)[0].n) // E",
                        "}"],
    "key_below_zero": [INT, FOR, "m.get(-1)[i].add(m.get(-1)[0].n) // E", "m.get(-1)[i].add(m.get(1)[0].n)",
                       "}"],
    "in_lambda": [INT, FOR, "m.get(0)[i].add(1)", "val f = func() -> Int { return m.get(0)[0].n } // E",
                  "show(f())", "}"],
    "in_task": [INT, FOR, "m.get(0)[i].add(1)", 'val h = spawn("t") { return m.get(0)[0].n } // E',
                "show(await h)", "}"],
    "inner_parallel": [INT, FOR, "for j in range(8) parallel {", "m.get(0)[j].add(1) // E", "}", "}"],
    "inner_parallel_own": ["var m = Map[Int, [[Acc]]]()", "var g: [[Acc]] = []",
                           "for q in range(8) { g.push(row()) }", "m.put(0, g.take())", FOR,
                           "for j in range(8) parallel {", "m.get(0)[i][j].add(1)", "}", "}"],
    "variable_copied": [INT, FOR, "var j = i", "j = 2", "m.get(0)[j].add(1) // E", "}"],
    "interface_values": [METERS, "m.put(0, meters())", "var out = [0, 0, 0, 0, 0, 0, 0, 0]", FOR, "m.get(0)[i].hit()",
               "out[i] = m.get(0)[i].count()", "out[i] = m.get(0)[0].count() // E",
               "out[i] = m.values().len() // E", "val c = m.copy() // E", "show(c.len())", "}"],
    "map_value_itself": ["var m = Map[Int, Meter]()", "m.put(0, Tick())", FOR, "m.get(i).hit() // E", "}"],
    "global": [FOR, "G.get(0)[i].add(G.get(0)[i].n + G.get(1)[0].n)", "}"],
    "global_other": [FOR, "G.get(0)[i].add(G.get(0)[0].n) // E", "}"],
    "handle": ["val b = shared Book()", FOR, "b.m.get(0)[i].add(b.m.get(0)[i].n + b.m.len())",
               "b.m.get(0)[i].add(b.m.get(0)[0].n) // E", "}"],
    "handle_of_map": ["val m = shared table()", FOR, "m.get(0)[i].add(m.len())",
                      "m.get(0)[i].add(m.get(0)[0].n) // E", "}"],
    "one_at_a_time": [INT, "val lk = Mutex(0)", FOR, "val g = lk.lock()", "m.get(0)[i].add(m.get(0)[0].n)", "}"],
    "two_names": ["var a = Desk()", "var b = Desk()", "a.same_key(b)", "a.other_key(a)", "a.other_text(a)",
                  "a.table(a)", "a.same_key(a) // E", "a.same_text(a) // E"],
}
# What the checked modes say of a line for a reason of their own: a value
# that holds an interface value is given to the call that changes it, and
# the global a turn may race on is one more error of the same line.
CHECKED = {"two_names": {"E0377"}, "global_other": {"E0380"}}


def cells(name):
    decls, item, other, whole, tables = HOLDERS[name]
    for w, write in WRITES.items():
        # What a `get` lends is changed by a method and in no other way
        # (E0235, E0267).
        if "get(" in item and not w.startswith("method"):
            continue
        for use, bad in USES:
            yield w, decls, write.format(L=item), use.format(L=item, O=other), bad
        for t in tables:
            yield w, decls, write.format(L=item), "out[i] = " + t, False


def program(name):
    lines = PRELUDE.splitlines()
    lines += ["func count(b: Bool) -> Int {", "    if b { return 1 }", "    return 0", "}",
              "func show(n: Int) { if n < 0 { println(\"{n}\") } }"]
    want, calls = {}, []
    for k, (w, decls, write, use, bad) in enumerate(cells(name)):
        lines.append(f"func cell_{k}() {{")
        lines += ["    " + d for d in decls]
        lines += ["    val apart = row()", "    var out = [0, 0, 0, 0, 0, 0, 0, 0]",
                  "    for i in range(8) parallel {", "        " + write, "        " + use]
        want[len(lines)] = (bad, w, use)
        lines += ["    }", '    println("{out[0]}")', "}"]
        calls.append(f"    cell_{k}()")
    lines += ["func main() {"] + calls + ["}"]
    return "\n".join(lines) + "\n", want


def extra():
    lines = (PRELUDE + EXTRA_PRELUDE).splitlines() + ["func show(n: Int) { if n < 0 { println(\"{n}\") } }"]
    want = {}
    for name, body in EXTRA.items():
        lines.append(f"func {name}() {{")
        for line in body:
            lines.append("    " + line.replace(" // E", ""))
            want[len(lines)] = (line.endswith("// E"), name, line.replace(" // E", ""))
        lines.append("}")
    lines += ["func main() {"] + [f"    {name}()" for name in EXTRA] + ["}"]
    return "\n".join(lines) + "\n", want


def errors(ironc, mode, path):
    p = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True,
                       text=True, timeout=300)
    out = p.stdout + p.stderr
    got = {}
    for code, line in re.findall(r"^error\[(E\d+)\].*\n\s*--> .*?:(\d+):\d+", out, re.M):
        got.setdefault(int(line), set()).add(code)
    if p.returncode not in (0, 1) or (p.returncode != 0) != bool(got):
        sys.exit(f"{path} {mode}: exit code {p.returncode}\n{out[:2000]}")
    return got


def main():
    ironc = os.path.abspath(sys.argv[1])
    keep = sys.argv[sys.argv.index("--keep") + 1] if "--keep" in sys.argv else None
    wrong = total = refused = 0
    with tempfile.TemporaryDirectory() as tmp:
        where = keep or tmp
        for name in [*HOLDERS, "extra"]:
            text, want = extra() if name == "extra" else program(name)
            path = os.path.join(where, name + ".iron")
            with open(path, "w") as f:
                f.write(text)
            for mode in ("off", "on", "strict"):
                got = errors(ironc, mode, path)
                for line, (bad, w, use) in want.items():
                    total += 1
                    refused += bad
                    have = got.pop(line, set())
                    if mode != "off" and name == "extra":
                        have -= CHECKED.get(w, set())
                    if have != ({"E0208"} if bad else set()):
                        wrong += 1
                        print(f"FAIL {name} {mode} {w} | {use}: {sorted(have) or 'accepted'}, want "
                              f"{'E0208' if bad else 'accepted'}")
                for line, have in got.items():
                    wrong += 1
                    print(f"FAIL {name} {mode} line {line}: {sorted(have)}, no error belongs there: "
                          f"{text.splitlines()[line - 1].strip()}")
    print(f"turn map matrix: {total} verdicts, {refused} of them refused, {wrong} wrong")
    sys.exit(1 if wrong else 0)


main()
