#!/usr/bin/env python3
"""A part read out of a value with no name, in a turn of a parallel `for`
(#4126).

`Named(Cp(3), "b").c` copies the part, and its `copy` block runs, when the
value it is read out of owns something (a String, a list, a handle, a `drop`
block). `Plain(Cp(3)).c` moves it, and no block runs. Which it is, is not
written down here, it is counted: every USE of every one of VALUES runs on one
thread first and says how often the block ran. Each is then the body of a
parallel `for`, in a build without the checker:

    `N` is 3 in every turn    refused with E0380 when the block of the part
                              ran, since all of them write one page; else
                              accepted
    `M` is 3 in every turn    the same for the block of what lies beside the
                              part (`e`), which is not read
    both are `i`              accepted: each turn has a page of its own

LEFT: copies that are not followed, and so not refused. A cell of it that is
refused fails the test: take it off the list.

Usage: turn_part_copy_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = """object Page {
    var n: Int
    init() { self.n = 0 }
}
val pages = [shared Page(), shared Page(), shared Page(), shared Page(), shared Page()]
func hit(p: shared Page) { p.n += 1 }
object Cp {
    var k: Int
    init(k: Int) { self.k = k }
    copy { hit(pages[self.k]) }
    readonly func me() -> Int { return self.k }
}
object Dr {
    val k: Int
    init(k: Int) { self.k = k }
    drop { }
}
interface Side { readonly func side() -> Int }
object Sq impl Side {
    val k: Int
    readonly func side() -> Int { return self.k }
}
enum Word {
    Is(String),
    No
}
enum Num {
    Is(Int),
    No
}
enum Hold {
    Is(Cp),
    No
}
object Plain { val c: Cp }
object Two {
    val c: Cp
    val e: Cp
}
object Numb {
    val c: Cp
    val n: Num
    val o: Int?
}
object Str {
    val c: Cp
    val s: String
}
object StrOpt {
    val c: Cp
    val s: String?
}
object Lst {
    val c: Cp
    val x: [Int]
}
object Mp {
    val c: Cp
    val m: Map[Int, Int]
}
object Drp {
    val c: Cp
    val d: Dr
}
object Hnd {
    val c: Cp
    val r: shared Dr
}
object Fnc {
    val c: Cp
    val f: func() -> Int
}
object Ifc {
    val c: Cp
    val i: Side
}
object Enm {
    val c: Cp
    val w: Word
}
object Fix {
    val c: Cp
    val a: [String; 2]
}
object FixNum {
    val c: Cp
    val a: [Int; 2]
}
object Gen[T] {
    val c: Cp
    val t: T
}
object Ini {
    val c: Cp
    val s: String
    init(k: Int) {
        self.c = Cp(k)
        self.s = "b"
    }
}
object Own {
    val c: Cp
    init(k: Int) { self.c = Cp(k) }
    drop { }
}
object OutPlain {
    val p: Plain
    val n: Int
}
object OutStr {
    val p: Plain
    val s: String
}
object InStr {
    val p: Str
    val n: Int
}
object Els {
    val xs: [Cp]
    val n: Int
}
object FixEls {
    val a: [Cp; 2]
    val s: String
}
object FixPlain { val a: [Cp; 2] }
object StrTwo {
    val c: Cp
    val e: Cp
    val s: String
}
object NumTwo {
    val c: Cp
    val e: Cp
    val n: Int
}
object InTwo { val t: NumTwo }
object InStrTwo { val t: StrTwo }
object LstStr { val xs: [StrTwo] }
object LstTwo { val xs: [NumTwo] }
object FixStr { val a: [StrTwo; 2] }
object FixTwo { val a: [NumTwo; 2] }
object Opt {
    val c: Cp?
    val s: String
}
object OptPlain { val c: Cp? }
object Pay {
    val c: Hold
    val s: String
}
object PayPlain { val c: Hold }
object Maker {
    val n: Int
    readonly func make() -> Str { return Str(Cp(self.n), "b") }
}
nocopy object Nc { val n: Int }
object HasNc {
    val c: Cp
    val x: Nc
}
object HasNcStr {
    val c: Cp
    val x: Nc
    val s: String
}
object OutNc {
    val p: HasNcStr
    val n: Int
}
val GATE = Mutex(0)
object Loud {
    val c: Cp
    init(k: Int) { self.c = Cp(k) }
    drop { GATE.lock().set(1) }
}
object Inh {
    val h: shared Plain
    val s: String
}
func loud(n: Int) -> Loud { return Loud(n) }
object LstIn { val xs: [InTwo] }
object LstInStr { val xs: [InStrTwo] }
object Far { val l: LstStr }
func fixstr(n: Int, m: Int) -> [StrTwo; 2] { return [StrTwo(Cp(n), Cp(m), "b"), StrTwo(Cp(n), Cp(m), "b")] }
func fixtwo(n: Int, m: Int) -> [NumTwo; 2] { return [NumTwo(Cp(n), Cp(m), 1), NumTwo(Cp(n), Cp(m), 1)] }
func strtwo(n: Int, m: Int) -> StrTwo { return StrTwo(Cp(n), Cp(m), "b") }
func plain(n: Int) -> Plain { return Plain(Cp(n)) }
func str(n: Int) -> Str { return Str(Cp(n), "b") }
func own(n: Int) -> Own { return Own(n) }
func outstr(n: Int) -> OutStr { return OutStr(Plain(Cp(n)), "b") }
func instr(n: Int) -> InStr { return InStr(Str(Cp(n), "b"), 1) }
func outplain(n: Int) -> OutPlain { return OutPlain(Plain(Cp(n)), 1) }
func drp(n: Int) -> Drp { return Drp(Cp(n), Dr(1)) }
func hnd(n: Int) -> shared Plain { return shared Plain(Cp(n)) }
func opt(n: Int) -> Opt { return Opt(Cp(n), "b") }
func res(n: Int) -> Result[Str, String] { return Result.Ok(Str(Cp(n), "b")) }
func resplain(n: Int) -> Result[Plain, String] { return Result.Ok(Plain(Cp(n))) }
func same[T](x: T) -> T { return x }
object Init {
    val c: Cp
    init(c: Cp) { self.c = c }
}
func look(c: Cp) -> Int { return c.k }
func give(c: Cp) -> Cp { return c }
func lookopt(c: Cp?) -> Int { return 1 }
func lookpay(c: Hold) -> Int { return 1 }
"""

# What has the part, and the way to it. (`N` is the page.)
VALUES = {
    "plain": "Plain(Cp(N)).c",
    "plain call": "plain(N).c",
    "two": "Two(Cp(N), Cp(N)).c",
    "numbers": "Numb(Cp(N), Num.Is(1), 2).c",
    "string": 'Str(Cp(N), "b").c',
    "string call": "str(N).c",
    "optional string": "StrOpt(Cp(N), null).c",
    "list": "Lst(Cp(N), [1]).c",
    "map": "Mp(Cp(N), Map()).c",
    "drop part": "Drp(Cp(N), Dr(1)).c",
    "drop part call": "drp(N).c",
    "handle part": "Hnd(Cp(N), shared Dr(1)).c",
    "function": "Fnc(Cp(N), func() -> Int { return 1 }).c",
    "interface": "Ifc(Cp(N), Sq(1)).c",
    "enum string": 'Enm(Cp(N), Word.Is("b")).c',
    "fixed strings": 'Fix(Cp(N), ["a", "b"]).c',
    "fixed numbers": "FixNum(Cp(N), [1, 2]).c",
    "generic string": 'Gen[String](Cp(N), "b").c',
    "generic number": "Gen[Int](Cp(N), 1).c",
    "init": "Ini(N).c",
    "drop block": "Own(N).c",
    "drop block call": "own(N).c",
    "deep plain": "OutPlain(Plain(Cp(N)), 1).p.c",
    "deep plain call": "outplain(N).p.c",
    "deep, outer owns": 'OutStr(Plain(Cp(N)), "b").p.c',
    "deep, outer owns, call": "outstr(N).p.c",
    "deep, inner owns": 'InStr(Str(Cp(N), "b"), 1).p.c',
    "deep, inner owns, call": "instr(N).p.c",
    "method": "Maker(N).make().c",
    "nocopy beside": "HasNc(Cp(N), Nc(1)).c",
    "nocopy beside, owns": 'HasNcStr(Cp(N), Nc(1), "b").c',
    "nocopy beside, deep": 'OutNc(HasNcStr(Cp(N), Nc(1), "b"), 1).p.c',
    "loud drop": "Loud(N).c",
    "loud drop call": "loud(N).c",
    "handle call": "hnd(N).c",
    "handle made there": "(shared Plain(Cp(N))).c",
    "behind a handle in it": 'Inh(shared Plain(Cp(N)), "b").h.c',
    "deep behind a handle": '(shared OutStr(Plain(Cp(N)), "b")).p.c',
    "given back whole": "same(str(N)).c",
    "given back whole plain": "same(plain(N)).c",
    "element": 'Els([Cp(N)], 1).xs[0]',
    "element of literal": "[Cp(N)][0]",
    "part of element": '[Str(Cp(N), "b")][0].c',
    "part of plain element": "[Plain(Cp(N))][0].c",
    "fixed element": 'FixEls([Cp(N), Cp(N)], "b").a[1]',
    "beside": 'StrTwo(Cp(N), Cp(M), "b").c',
    "beside call": "strtwo(N, M).c",
    "beside plain": "NumTwo(Cp(N), Cp(M), 1).c",
    "beside element": '[StrTwo(Cp(N), Cp(M), "b")][0].c',
    "beside plain element": "[NumTwo(Cp(N), Cp(M), 1)][0].c",
    "part of an element in a field": 'LstStr([StrTwo(Cp(N), Cp(M), "b")]).xs[0].c',
    "part of a plain element in a field": "LstTwo([NumTwo(Cp(N), Cp(M), 1)]).xs[0].c",
    "part of a fixed element": 'FixStr([StrTwo(Cp(N), Cp(M), "b"), StrTwo(Cp(N), Cp(M), "b")]).a[1].c',
    "part of a plain fixed element": "FixTwo([NumTwo(Cp(N), Cp(M), 1), NumTwo(Cp(N), Cp(M), 1)]).a[1].c",
    "part of a fixed element, call": "fixstr(N, M)[1].c",
    "part of a plain fixed element, call": "fixtwo(N, M)[1].c",
    "deep in an element": 'LstInStr([InStrTwo(StrTwo(Cp(N), Cp(M), "b"))]).xs[0].t.c',
    "deep in a plain element": "LstIn([InTwo(NumTwo(Cp(N), Cp(M), 1))]).xs[0].t.c",
    "deep in an unnamed element": '[InStrTwo(StrTwo(Cp(N), Cp(M), "b"))][0].t.c',
    "deep in an unnamed plain element": "[InTwo(NumTwo(Cp(N), Cp(M), 1))][0].t.c",
    "list far down": 'Far(LstStr([StrTwo(Cp(N), Cp(M), "b")])).l.xs[0].c',
    "fixed element plain": "FixPlain([Cp(N), Cp(N)]).a[1]",
}
# The part holds the one with the block.
WHOLE = {
    "whole object": ("Plain", 'OutStr(Plain(Cp(N)), "b").p'),
    "whole object plain": ("Plain", "OutPlain(Plain(Cp(N)), 1).p"),
    "whole string": ("Str", 'InStr(Str(Cp(N), "b"), 1).p'),
    "whole string call": ("Str", "instr(N).p"),
    "optional": ("Cp?", 'Opt(Cp(N), "b").c'),
    "optional call": ("Cp?", "opt(N).c"),
    "optional plain": ("Cp?", "OptPlain(Cp(N)).c"),
    "payload": ("Hold", 'Pay(Hold.Is(Cp(N)), "b").c'),
    "payload plain": ("Hold", "PayPlain(Hold.Is(Cp(N))).c"),
}

USES = {
    "val": "val p = X",
    "var": "var p = X\np.k = 1",
    "lent": "val p = look(X)",
    "lent beside": "val p = look(X) + look(X)",
    "number": "val p = X.k",
    "number of two": "val p = X.k + X.k",
    "method": "val p = X.me()",
    "copy": "val p = X.copy()",
    "copy lent": "val p = look(X.copy())",
    "copy number": "val p = X.copy().k",
    "given back": "val p = give(X)",
    "given back, any": "val p = same(X)",
    "in a list": "val p = [X]",
    "second in a list": "val p = [Cp(N), X]",
    "field": "val p = Plain(X)",
    "field of an unnamed": 'val p = Str(X, "a").c',
    "init": "val p = Init(X)",
    "tuple": "val p = (X, 1)",
    "taken apart": "val (p, q) = (X, 1)",
    "payload": "val p = Hold.Is(X)",
    "handle": "val p = shared Plain(X)",
    "push": "var p: [Cp] = []\np.push(X)",
    "put": "var p: Map[Int, Cp] = Map()\np.put(1, X)",
    "assign": "var p = Cp(1)\np = X",
    "assign field": "var p = Plain(Cp(1))\nvar q = Two(Cp(1), Cp(1))\nq = Two(X, Cp(1))",
    "optional": "val p: Cp? = X",
    "returned": "val f = func() -> Cp { return X }\nval p = f()",
    "text": 'val p = "{X.k}"',
    "condition": "if X.k == 9 { println(\"no\") }",
    "loop": "for q in range(2) { val p = X }",
    "arm": "match 1 {\n    1 -> { val p = X }\n    else -> { }\n}",
}
WHOLE_USES = {
    "val": "val p = X",
    "copy": "val p = X.copy()",
    "in a list": "val p = [X]",
    "tuple": "val p = (X, 1)",
    "typed": "val p: T = X",
    "push": "var p: [T] = []\np.push(X)",
    "given back, any": "val p = same(X)",
}
MORE = {
    "optional tested": 'val p = Opt(Cp(N), "b").c == null',
    "optional tested call": "val p = opt(N).c != null",
    "optional lent": "val p = lookopt(opt(N).c)",
    "payload lent": 'val p = lookpay(Pay(Hold.Is(Cp(N)), "b").c)',
    "payload matched": 'match Pay(Hold.Is(Cp(N)), "b").c {\n    Hold.Is(q) -> { val z = q.k }\n    Hold.No -> { }\n}',
    "payload matched plain": "match PayPlain(Hold.Is(Cp(N))).c {\n    Hold.Is(q) -> { val z = q.k }\n    Hold.No -> { }\n}",
    "awaited": 'val h = spawn("t") { return Str(Cp(N), "b") }\nval p = (await h).c',
    "awaited plain": 'val h = spawn("t") { return Plain(Cp(N)) }\nval p = (await h).c',
    "copied whole": 'val h = Str(Cp(N), "b")\nval p = h.copy().c',
    "copied whole plain": "val h = Plain(Cp(N))\nval p = h.copy().c",
    "tuple call": 'val t = (Str(Cp(N), "b").c, Plain(Cp(N)).c)',
    "after another": 'val p = Plain(Cp(N)).c\nval q = Str(Cp(N), "b").c',
    "other page": 'val q = Str(Cp(N), "b").c',
    "of a function value": 'val f = func() -> Str { return Str(Cp(N), "b") }\nval p = f().c',
    "of a function value, plain": "val f = func() -> Plain { return Plain(Cp(N)) }\nval p = f().c",
    "get_or": 'var m: Map[Int, Str] = Map()\nval p = m.get_or(1, Str(Cp(N), "b")).c',
    "get_or plain": "var m: Map[Int, Plain] = Map()\nval p = m.get_or(1, Plain(Cp(N))).c",
    "tried": 'val f = func() -> Result[Int, String] {\n    val p = (try res(N)).c\n    return Result.Ok(1)\n}\nval q = f()',
    "tried plain": 'val f = func() -> Result[Int, String] {\n    val p = (try resplain(N)).c\n    return Result.Ok(1)\n}\nval q = f()',
    "deferred": "defer look(str(N).c.copy())",
    "in a callee": 'val f = func(k: Int) -> Cp { return Str(Cp(k), "b").c }\nval p = f(N)',
    "then an index": 'val p = Plain(Cp(N)).c\nval q = Str(Cp(p.k), "b").c',
    "spread": "val p = [plain(N).c, plain(N).c]",
}
LEFT = set()


def shapes():
    out = {}
    for value, way in VALUES.items():
        for use, text in USES.items():
            out["%s, %s" % (value, use)] = text.replace("X", way)
    for value, (kind, way) in WHOLE.items():
        for use, text in WHOLE_USES.items():
            out["%s, %s" % (value, use)] = re.sub(r"\bT\b", kind, text).replace("X", way)
    out.update(MORE)
    return out


def indent(text, by):
    return "".join(" " * by + line + "\n" for line in text.split("\n"))


def call(args):
    p = subprocess.run(args, capture_output=True, text=True, timeout=600)
    return p.returncode, p.stdout + p.stderr


def counted(ironc, tmp, part):
    """How often the block of the part, and that of the one beside it, runs in
    each of the shapes, on one thread."""
    text = HEAD
    for i, body in enumerate(part.values()):
        text += "func shape%d(N: Int, M: Int) {\n%s}\n" % (i, indent(body, 4))
    text += "func main() {\n    var was = 0\n    var also = 0\n"
    for i in range(len(part)):
        text += "    was = pages[3].n\n    also = pages[4].n\n    shape%d(3, 4)\n    println(\"= {pages[3].n - was} {pages[4].n - also}\")\n" % i
    path = os.path.join(tmp, "all%d.iron" % id(part))
    with open(path, "w") as f:
        f.write(text + "}\n")
    code, out = call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if code:
        sys.exit("the shapes do not build:\n" + out[:4000])
    code, out = call([path + ".out"])
    got = [tuple(map(int, line[2:].split())) for line in out.split("\n") if line.startswith("= ")]
    if code or len(got) != len(part):
        sys.exit("the shapes do not run:\n" + out[-2000:])
    return dict(zip(part, got))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    every = shapes()
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        names = list(every)
        parts = [{n: every[n] for n in names[i:i + 100]} for i in range(0, len(names), 100)]
        copies = {}
        for got in ex.map(lambda part: counted(ironc, tmp, part), parts):
            copies.update(got)

        def loop(cell):
            _, name, same = cell
            return ("    for i in range(3) parallel {\n        val N = %s\n        val M = %s\n%s    }\n"
                    % ("3" if same == "N" else "i", "3" if same == "M" else "i", indent(every[name], 8)))

        def runs_of(cell):
            _, name, same = cell
            return copies[name]["NM".index(same)] if same else 0

        def one(cell):
            at, name, same = cell
            path = os.path.join(tmp, "c%d%s.iron" % (at, same))
            with open(path, "w") as f:
                f.write("%sfunc main() {\n%s}\n" % (HEAD, loop(cell)))
            code, out = call([ironc, "check", "--borrow-check=off", path])
            codes = set(re.findall(r"error\[(E\d+)\]", out))
            if code and codes != {"E0380"}:
                return name, "another error: " + out[:600]
            runs = runs_of(cell)
            if runs and not code:
                return name, "a block runs %d times (%s), and that is accepted" % (runs, same)
            if code and not runs:
                return name, "no block runs on one page (%s), and that is refused" % (same or "neither")
            return None

        def group(cells):
            """Many loops in one program. Each that does not have the answer it
            should have is asked again on its own."""
            text, ends = HEAD, []
            for k, cell in enumerate(cells):
                text += "func loop%d() {\n%s}\n" % (k, loop(cell))
                ends.append(text.count("\n"))
            path = os.path.join(tmp, "g%d%s%d.iron" % (cells[0][0], cells[0][2], bool(runs_of(cells[0]))))
            with open(path, "w") as f:
                f.write(text + "func main() {\n%s}\n" % "".join("    loop%d()\n" % k for k in range(len(cells))))
            _, out = call([ironc, "check", "--borrow-check=off", path])
            refused, other = set(), False
            for code, line in re.findall(r"error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out):
                other |= code != "E0380"
                refused.add(sum(1 for end in ends if end < int(line)))
            other |= len(re.findall(r"error\[E", out)) < len(refused)
            again = [c for k, c in enumerate(cells) if other or (k in refused) != bool(runs_of(c))]
            return [b for b in map(one, again) if b]

        cells = [(i, n, same) for i, n in enumerate(names) for same in ("", "N", "M") if same != "M" or re.search(r"\bM\b", every[n])]
        kinds = {}
        for cell in cells:
            kinds.setdefault(bool(runs_of(cell)), []).append(cell)
        groups = [kind[i:i + 20] for kind in kinds.values() for i in range(0, len(kind), 20)]
        bad = [b for found in ex.map(group, groups) for b in found]
    silent = {name for name, why in bad if why.startswith("a block")}
    bad = [b for b in bad if not (b[0] in LEFT and b[1].startswith("a block"))]
    bad += [(name, "in LEFT and refused: take it off") for name in sorted(LEFT - silent)]
    for name, why in bad:
        print("%s: %s" % (name, why))
    copying = sum(1 for n in copies.values() if any(n))
    print("turn_part_copy_matrix %s: %d shapes that copy and %d that do not, %d loops, %d wrong"
          % ("FAILED" if bad else "OK", copying, len(copies) - copying, len(cells), len(bad)))
    return 1 if bad or copying < 500 or len(copies) - copying < 300 else 0   # a table that lost its shapes must not pass


if __name__ == "__main__":
    sys.exit(main())
