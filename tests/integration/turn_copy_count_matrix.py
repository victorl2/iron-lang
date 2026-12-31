#!/usr/bin/env python3
"""What a `copy` block that changes only its own object leaves (#4115).

Nobody sees such a block run, but what it left is in the copy: `if v.g == 1`
says which page a turn writes. The shapes of turn_copy_order_matrix.py run here
with blocks that count and do nothing else. After each one the turn writes the
page that the count of one of its names says, and the program tells which page
that is. Another turn writes

    that page               refused with E0380, or not followed
    all the pages but it    accepted

A count that the pass takes to be another one fails, in the first or the second.
How many are followed is held to a number, so that none gets lost unseen.

Usage: turn_copy_count_matrix.py IRONC [--jobs N] [--part K/N] [--drop] [--show]
"""
import argparse
import concurrent.futures
import os
import re
import sys
import tempfile

import turn_copy_order_matrix as order
import turn_copy_value_matrix as value

PAGES = 12
FOLLOWED = 0.8   # of the names that have a count
FOLLOWED_DROP = 0.6
PARTS = (".g", ".c.g", ".a.g", "[0].g", "[1].g", "[0].a.g", "[0].c.g", ".xs[0].g", ".p.c.g")

# Tables whose keys or values count, and which entry a turn finds.
TABLES = {
    "values of a map": ("var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nm.put(2, Cp(2))\nm.put(3, Cp(3))\nvar t = 0\nfor v in m.values() { t += v.g }", "t"),
    "values kept": ("var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nval q = m.values()\nval z = q[0]", "z.g"),
    "pairs": ("var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nvar t = 0\nfor (k, v) in m { t = v.g }", "t"),
    "get of a copy": ("var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nval q = m.copy()", "q.get(1).g"),
    "get twice": ("var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nval q = m.get(1)\nval z = q", "z.g"),
    "keys of a set": ("var m: Set[Ky] = Set()\nm.add(Ky(1))\nvar t = 0\nfor k in m { t = k.g }", "t"),
    "keys of a copy": ("var m: Set[Ky] = Set()\nm.add(Ky(1))\nval q = m.copy()\nvar t = 0\nfor k in q { t = k.g }", "t"),
    "keys()": ("var m: Map[Ky, Int] = Map()\nm.put(Ky(1), 1)\nval q = m.keys()", "q[0].g"),
    "key named": ("var m: Set[Ky] = Set()\nval c = Ky(1)\nm.add(c)\nvar t = 0\nfor k in m.keys() { t = k.g }", "t"),
}

# What `return` copies and what it moves: by the type, by how the name was made,
# and by who else has it.
RETURNED = {
    "val": "val p: {t} = {new}\n",
    "var": "var p: {t} = {new}\n",
    "var of a lambda": "var p: {t} = {new}\nval h = func() -> Void {{ p = {new} }}\nh()\n",
    "var a lambda reads": "var p: {t} = {new}\nval h = func() -> Int {{ return {read} }}\nval u = h()\n",
    "var of a task": "var p: {t} = {new}\nval h = spawn(\"t\") {{ p = {new} }}\nawait h\n",
    "var of a later lambda": "var p: {t} = {new}\nif NO {{ return p }}\nval h = func() -> Void {{ p = {new} }}\nh()\n",
    "val out of forEach": "var p: {t} = {new}\nval xs = [1]\nxs.forEach(func(x: Int) {{ p = {new} }})\n",
}

# Reads whose copies the program makes in another way than the pass follows, or
# may: nothing false may be said of them, and nothing has to be.
UNTOLD = {}
LISTS = "val xs = [Cp(1), Cp(2)]\nval ys = [xs.copy(), xs.copy()]\nvar m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nvar ml: Map[Int, [Cp]] = Map()\nml.put(1, [Cp(1)])\n"
for read in ("[Cp(1)][0].g", "xs.copy()[0].g", "xs[0..1][0].g", "xs.filter(func(c: Cp) -> Bool { return true })[1].g", "m.values()[0].g",
             "ml.get(1)[0].g", "ys[0].copy()[1].g", "ys.copy()[0][1].g", "xs.copy().copy()[0].g", "twins(xs)[0].g"):
    UNTOLD["kept: " + read] = (LISTS + "val t = %s" % read, "t")
    UNTOLD["asked: " + read] = (LISTS + "var t = 5\nif %s == 1 { t = 6 }" % read, "t")
    UNTOLD["given: " + read] = (LISTS, read)
    UNTOLD["added: " + read] = (LISTS, read + " + 1")
for n in (2, 5, 20, 65):
    fill = "var m: Set[Ky] = Set()\nfor q in range(%d) { m.add(Ky(q)) }\n" % n
    for what, made in (("copied", "val z = m.copy()"), ("in a list", "val l = [m.copy()]\nval q = l.copy()\nval z = q[0].copy()"), ("a value", "var o: Map[Int, Set[Ky]] = Map()\no.put(1, m.copy())\nval q = o.copy()\nval z = q.get(1)"),
                       ("twice", "val y = m.copy()\nval z = y.copy()")):
        for ask, count in (("len", "z.len() % 12"), ("has", "if_so(z.has(Ky(1)))")):
            UNTOLD["%d keys %s, %s" % (n, what, ask)] = (fill + made, count)


def returns():
    """The functions of RETURNED, and what a turn asks of each."""
    text = "var NO = false\nenum Kind {\n    A(Cp),\n    N\n}\nobject Wrap {\n    var v: Cp\n    init() { self.v = Cp(1) }\n}\nfunc if_so(b: Bool) -> Int {\n    if b { return 1 }\n    return 0\n}\n" \
           "func twins(xs: [Cp]) -> [Cp] { return [xs[0], xs[0]] }\n"
    asked = {}
    for t, new, read in (("Cp", "Cp(1)", "{x}.g"), ("Wrap", "Wrap()", "{x}.v.g"), ("Cp?", "Cp(1)", None), ("Wrap?", "Wrap()", None), ("Kind", "Kind.A(Cp(1))", None)):
        for how, body in RETURNED.items():
            name = "ret%d" % len(asked)
            text += "func %s() -> %s {\n%s    return p\n}\n" % (name, t, value.indent(body.format(t=t, new=new, read=read.format(x="p") if read else "asks%s(p)" % t.rstrip("?")), 4))
            asks = "val x = %s()\n" % name
            if read:
                asked["return %s, %s" % (t, how)] = (asks, read.format(x="x"))
            elif t == "Kind":
                asked["return %s, %s" % (t, how)] = (asks + "var t = 9\nmatch x {\n    Kind.A(v) -> { t = v.g }\n    Kind.N -> { }\n}", "t")
            else:
                asked["return %s, %s" % (t, how)] = (asks + "var t = 9\nif x != null { t = %s }" % ("x.g" if t == "Cp?" else "x.v.g"), "t")
    text += "func asksCp(p: Cp?) -> Int { return if_so(p == null) }\nfunc asksWrap(p: Wrap?) -> Int { return if_so(p == null) }\nfunc asksKind(p: Kind) -> Int { return 0 }\n"
    return text, asked


RETURNS, ASKED = returns()
UNTOLD.update(ASKED)


def head(drop):
    text, blocks = re.subn(r"copy \{ ev\(self\.k\) \}", "copy { self.g += 1 }" + ("\n    drop { DL.lock().set(1) }" if drop else ""), value.HEAD + order.MORE_HEAD)
    text, inits = re.subn(r"(object \w+(?: impl \w+)? \{\n    var k: Int\n)    init\(k: Int\) \{ self\.k = k \}",
                          r"\1    var g: Int\n    init(k: Int) {\n        self.k = k\n        self.g = 0\n    }", text)
    if blocks != inits:
        sys.exit("a type with a block has no count of its copies")
    return text + RETURNS


START = """object Page {
    var n: Int
    init() { self.n = 0 }
}
var pages = [%s]
func hit(p: shared Page) { p.n += 1 }
func ev(n: Int) { }
val DL = Mutex(0)
func wr(n: Int) { hit(pages[n]) }
""" % ", ".join(["shared Page()"] * PAGES)


def candidates():
    for name, (body, count) in TABLES.items():
        yield name, body, count
    for name, (body, count) in UNTOLD.items():
        yield name, body, count
    shapes = dict(value.SHAPES)
    shapes.update(order.MORE)
    for name, body in shapes.items():
        for of in dict.fromkeys(re.findall(r"^(?:val|var) (\w+)\b", body, re.M)):
            for part in PARTS:
                yield name, body, of + part


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--part", default="1/1")
    ap.add_argument("--drop", action="store_true", help="each type has a `drop` block too, which others can see")
    ap.add_argument("--show", action="store_true")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split("/"))
    start = START + head(a.drop)
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        def call(at, text, *args):
            path = os.path.join(tmp, "%s.iron" % at)
            with open(path, "w") as f:
                f.write(text)
            return value.call([ironc, *args, "--borrow-check=off", path] + (["-o", path + ".out"] if args[0] == "build" else []))

        def shape(at, body, count):
            return "func shape%s(n: Int, i: Int) {\n%s    println(\"@%s {%s}\")\n}\n" % (at, value.indent(body, 4), at, count)

        # Which of the names have a count? The ones the compiler has no error in.
        there = list(candidates())
        while True:
            lines, text = [], start
            for k, c in enumerate(there):
                piece = shape(k, c[1], c[2])
                text += piece
                lines += [k] * piece.count("\n")
            before = start.count("\n")
            code, out = call("names", text + "func main() { }\n", "check")
            wrong = {lines[int(n) - before - 1] for n in re.findall(r"^error.*\n  --> [^\n]*?:(\d+):", out, re.M) if before < int(n) <= before + len(lines)}
            if not wrong:
                break
            there = [c for k, c in enumerate(there) if k not in wrong]
        if code:
            sys.exit("the shapes have another error:\n" + out[:3000])
        lost = [n for n in UNTOLD if n not in [c[0] for c in there]]
        if lost:
            sys.exit("turn_copy_count_matrix FAILED: these are not accepted: " + ", ".join(lost))
        there = there[part - 1::parts]
        code, out = call("all", start + "".join(shape(k, c[1], c[2]) for k, c in enumerate(there)) + "func main(args: [String]) {\n    val at = args[0]\n" +
                         "".join('    if at == "%d" { shape%d(0, 0) }\n' % (k, k) for k in range(len(there))) + "}\n", "build")
        if code:
            sys.exit("the shapes do not build:\n" + out[:3000])
        ran = list(ex.map(lambda k: value.call([os.path.join(tmp, "all.iron.out"), str(k)]), range(len(there))))
        found = [re.search(r"^@\d+ (-?\d+)$", out, re.M) if code == 0 else None for code, out in ran]
        there = [c for c, f in zip(there, found) if f]     # (one of an empty list stops)
        counts = [int(f.group(1)) for f in found if f]

        def cell(job):
            k, same = job
            name, body, count = there[k]
            pages = [p for p in range(PAGES) if (p == counts[k]) == same]
            text = start + "func main() {\n    for i in range(2) parallel {\n        val n = 0\n        if i == 0 {\n%s            wr(%s)\n        } else {\n%s        }\n    }\n}\n" % (
                value.indent(body, 12), count, "".join("            wr(%d + i)\n" % (p - 1) for p in pages))
            return value.refused(ironc, os.path.join(tmp, "c%d%d.iron" % (k, same)), text)

        jobs = [(k, same) for k in range(len(there)) for same in (True, False)]
        bad, silent = [], []
        for (k, same), (is_refused, out) in zip(jobs, ex.map(cell, jobs)):
            what = "%s, %s, which is %d" % (there[k][0], there[k][2], counts[k])
            if is_refused is None:
                bad.append(what + ": another error: " + out[:600])
            elif is_refused and not same:
                bad.append(what + ": taken to be another count: " + out[:600])
            elif same and not is_refused:
                silent.append(what)
    for line in bad + (silent if a.show else []):
        print(line)
    must = [c for c in there if c[0] not in UNTOLD]
    followed = len(must) - sum(1 for s in silent if s.split(", which is")[0].rsplit(", ", 1)[0] not in UNTOLD)
    enough = followed >= (FOLLOWED_DROP if a.drop else FOLLOWED) * len(must) and len(must) * parts >= 300 and (len(there) - len(must)) * parts >= 80
    print("turn_copy_count_matrix %s: %d counts, %d of them followed, %d more, %d wrong" %
          ("OK" if enough and not bad else "FAILED", len(must), followed, len(there) - len(must), len(bad)))
    return 0 if enough and not bad else 1


if __name__ == "__main__":
    sys.exit(main())
