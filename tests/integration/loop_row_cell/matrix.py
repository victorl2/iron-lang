#!/usr/bin/env python3
"""A cell of a row replaced under a `for` loop over the rows (#2331).

The variable of `for row in g` is the row as it sits in `g`. A row that is a
growable list is a buffer and two numbers, so a cell lies behind it: after
`g[0][1] = v` the variable reads the new cell, and the program is accepted in
every mode (manual 4.6 and 6.9.7). A row that holds its cells itself (an array
of fixed size, a bounded vector) is copied with them, and so is the cell a
loop over the row reads: there the same statement is E0377 on every build.

  outer    what the loop is over
  row      what holds the cells
  cell     the type of a cell that owns memory
  write    how the cell is replaced, by the body or by a function
  read     how the loop variable is read after it

An accepted program is built without the checker, in debug and in release. It
makes no invalid read or write and no leak under valgrind, and prints what its
twin prints: the same program over the indices of `g`, which names `g[r]`
wherever the loop names `row`.

Usage: matrix.py IRONC OUTDIR [-j N] [--only TEXT] [--no-valgrind]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Tag {
    var label: String
    init(i: Int) { self.label = name(i) }
}
interface Shape { readonly func label() -> String }
object Square impl Shape {
    val n: String
    readonly func label() -> String { return self.n }
}
object Circle impl Shape {
    val n: String
    val r: Int
    readonly func label() -> String { return "{self.n} {self.r}" }
}
'''

# name: (type, a value made of the number {0}, the text of the cell `c`)
CELLS = {
    "string": ("String", "name({0})", "return c"),
    "list": ("[String]", "[name({0}), name({0} + 1)]", "return c[1]"),
    "object": ("Tag", "Tag({0})", "return c.label"),
    "optional": ("String?", "name({0})", 'if c != null { return c }\n    return "none"'),
    "interface": ("Shape", "Square(name({0}))", "return c.label()"),
    "handle": ("shared Tag", "shared Tag({0})", "return c.label"),
}
# The value written, where it is not another one of the same kind.
WRITTEN = {"interface": "Circle(name({0}), {0})"}

OUTERS = {"list": "[{0}]", "array": "[{0}; 2]"}
ROWS = {                       # type, the cells behind the variable?
    "list": ("[{0}]", True),
    "field": ("[{0}]", True),   # `row.cells` of an object
    "array": ("[{0}; 2]", False),
    "bounded": ("[{0}; <=4]", False),
}
WRITES = {
    "assign": "g[0]{f}[1] = {v}",
    "index": "for i in range(2) {{ g[0]{f}[i] = {v} }}",
    "set": "g[0]{f}.set(1, {v})",
    "function": "change(g)",
}
READS = {
    "after": "println(show(row{f}[1]))",
    "kept": "val k = show(row{f}[1])\n        {w}\n        println(k)\n        println(show(row{f}[1]))",
    "lent": "println(all(row{f}))",
    "every": "for j in range(row{f}.len()) {{ println(show(row{f}[j])) }}",
    "inner": "for c in row{f} {{\n            {w}\n            println(show(c))\n        }}",
}


def cells():
    for o in OUTERS:
        for r in ROWS:
            for c in CELLS:
                for w in WRITES:
                    if w == "set" and r == "array":
                        continue
                    for d in READS:
                        yield "/".join((o, r, c, w, d)), (o, r, c, w, d)


def program(cell, twin):
    o, r, c, w, d = cell
    ctype, make, text = CELLS[c]
    f = ".cells" if r == "field" else ""
    rtype = ROWS[r][0].format(ctype)
    gtype = OUTERS[o].format("Holder" if r == "field" else rtype)
    value = WRITTEN.get(c, make).format(9)
    out = HEAD + "func show(c: %s) -> String {\n    %s\n}\n" % (ctype, text)
    out += ("func all(cs: %s) -> String {\n    var t = \"\"\n"
            "    for i in range(cs.len()) { t += show(cs[i]) }\n    return t\n}\n" % rtype)
    out += "func row_of(i: Int) -> %s {\n    val r: %s = [%s, %s]\n    return r\n}\n" % (
        rtype, rtype, make.format("i"), make.format("i + 1"))
    if r == "field":
        out += "object Holder {\n    var cells: %s\n    init(i: Int) { self.cells = row_of(i) }\n}\n" % rtype
    if w == "function":
        out += "func change(var g: %s) { g[0]%s[1] = %s }\n" % (gtype, f, value)
    change = WRITES[w].format(f=f, v=value)
    body = READS[d].format(f=f, w=change)
    if d not in ("kept", "inner"):
        body = change + "\n        " + body
    head = "for row in g {"
    if twin:
        head = "for r in range(g.len()) {"
        body = re.sub(r"\brow\b", "g[r]", body)
        if d == "inner":
            body = body.replace("for c in g[r]%s {" % f, "for q in range(g[r]%s.len()) {" % f)
            body = body.replace("show(c)", "show(g[r]%s[q])" % f)
    row = "Holder({0})" if r == "field" else "row_of({0})"
    out += "func main() {\n    var g: %s = [%s, %s]\n    %s\n        %s\n    }\n    println(show(g[0]%s[1]))\n}\n" % (
        gtype, row.format(1), row.format(3), head, body, f)
    return out


def run(cmd, timeout=300):
    """One that hangs, or is slow on a busy machine, ends as a failure that says so."""
    try:
        return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(cmd, 124, "no end after %d s: %s\n" % (timeout, cmd[0]))


def expected(cell, mode):
    """The codes `check` gives: none, or E0377."""
    _, r, _, w, d = cell
    if ROWS[r][1] and d != "inner":
        return set()
    # A change a function makes is seen with the checker alone.
    return set() if w == "function" and mode == "off" else {"E0377"}


def judge(args, name, cell):
    base = os.path.join(args.out, name.replace("/", "-"))
    src, twin = base + ".iron", base + "-twin.iron"
    with open(src, "w") as fh:
        fh.write(program(cell, False))
    with open(twin, "w") as fh:
        fh.write(program(cell, True))
    bad = []
    for mode in ("off", "on", "strict"):
        r = run([args.ironc, "check", "--borrow-check=" + mode, src])
        codes = set(re.findall(r"error\[(E\d+)\]", r.stdout))
        want = expected(cell, mode)
        if codes != want or (r.returncode != 0) != bool(want):
            bad.append("%s: %s, expected %s" % (mode, sorted(codes) or "accepted", sorted(want) or "accepted"))
    ran = 0
    if not bad and not expected(cell, "on"):
        r = run([args.ironc, "build", "--borrow-check=off", twin, "-o", base + "-twin.bin"])
        if r.returncode:
            return name, ["the twin does not build:\n" + r.stdout[-600:]], 0
        want = run([base + "-twin.bin"], timeout=60)
        if want.returncode:
            return name, ["the twin stops:\n" + want.stdout[-600:]], 0
        for how in ([], ["--release"]):
            r = run([args.ironc, "build", "--borrow-check=off"] + how + [src, "-o", base + ".bin"])
            if r.returncode:
                bad.append("does not build %s:\n%s" % (how, r.stdout[-600:]))
                continue
            got = run([base + ".bin"], timeout=60)
            ran += 1
            if got.returncode or got.stdout != want.stdout:
                bad.append("%s prints (exit %d)\n%sthe twin\n%s" % (how, got.returncode, got.stdout, want.stdout))
            elif args.valgrind and not how:
                v = run([args.valgrind, "-q", "--error-exitcode=9", "--leak-check=full",
                         "--errors-for-leak-kinds=definite", base + ".bin"], timeout=300)
                if v.returncode:
                    bad.append("valgrind:\n" + v.stdout[-1200:])
    if not bad:
        for f in (src, twin, base + ".bin", base + "-twin.bin"):
            if os.path.exists(f):
                os.remove(f)
    return name, bad, ran


def grown(args):
    """A cell given a value of another implementor is added to the storage of
    that one, which a row of interface values has beside the others. When it
    has to grow, the variable of the loop would keep the old one: the program
    stops, as it does for such an assignment in a loop over the list itself."""
    src = os.path.join(args.out, "grown.iron")
    with open(src, "w") as fh:
        fh.write(HEAD + '''func main() {
    var g: [[Shape]] = [[]]
    for i in range(40) { g[0].push(Square(name(i))) }
    for row in g {
        for i in range(40) { g[0][i] = Circle(name(i), i) }
        println("went on: {row[39].label()}")
    }
}
''')
    r = run([args.ironc, "build", "--borrow-check=off", src, "-o", src + ".bin"])
    if r.returncode == 0:
        r = run([src + ".bin"])
        if r.returncode and "list changed while" in r.stdout and "went on" not in r.stdout:
            return True
    print("FAIL grown: expected a stop, got exit %d\n%s" % (r.returncode, r.stdout[-600:]))
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("out")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--no-valgrind", action="store_true")
    args = ap.parse_args()
    args.valgrind = None if args.no_valgrind else shutil.which("valgrind")
    os.makedirs(args.out, exist_ok=True)
    todo = [(n, c) for n, c in cells() if args.only in n]
    failed = refused = ran = 0
    with ThreadPoolExecutor(args.j) as pool:
        for (n, c), (name, bad, k) in zip(todo, pool.map(lambda t: judge(args, *t), todo)):
            ran += k
            refused += bool(expected(c, "on"))
            if bad:
                failed += 1
                print("FAIL %s\n  %s" % (name, "\n  ".join(bad)))
    print("%d programs, %d refused, %d runs, %d failed, valgrind %s" %
          (len(todo), refused, ran, failed, "yes" if args.valgrind else "no"))
    if not args.only and not grown(args):
        failed += 1
    if failed or not todo:
        return 1
    print("loop_row_cell OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
