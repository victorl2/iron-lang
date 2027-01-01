#!/usr/bin/env python3
"""A list kept in columns changes while something holds an element of it, or
a part of one (#2757, #2917).

What is held, guarded or noted in a list goes by an address. In columns each
member of an element has an address of its own, and a list that grew, or
whose elements shifted, left the holds behind: such a list stopped under
every one of them, where the same list in rows goes on. The holds follow the
members now. So the list in rows is the oracle: each program is built with
the list in columns and in rows, both without the checker, and each cell must
print the same, end the same and stop with the same message. The cells that
run are run once more in one process under valgrind: no memory error and no
leak.

Two differences are known (KNOWN). Where the list ends under a part with a
`drop` block, both stop, in columns before the first block of an element ran.
A whole row that holds a `nocopy` object is lent to a call by its address in
columns, and the list stays as it is for the call (#2917).

  KINDS    what the rows own.
  PLACES   where the list is kept; `unsaid`: under a type without the layout.
  USES     what holds the element of row 1 (of three).
  CHANGES  what happens to the list meanwhile, in round AT of a loop.

usage: matrix.py IRONC [--jobs N] [--shard K/N] [--only SUBSTRING]
"""
import argparse
import concurrent.futures
import os
import resource
import shutil
import subprocess
import sys
import tempfile

BASE = """import os
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String
    readonly func after(f: func(Int) -> Void) -> String }
object Circle impl Shape {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func label() -> String { return self.tag.upper() }
    readonly func after(f: func(Int) -> Void) -> String { f(0)  return self.tag.upper() }
}
object Wide impl Shape {
    var tag: String
    var pts: [Int]
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var g: Int
    var h: Int
    init(i: Int) { self.tag = name(i)  self.pts = [i, i]  self.a = i  self.b = 0  self.c = 0  self.d = 0  self.e = 0  self.g = 0  self.h = 0 }
    readonly func label() -> String { return "{self.tag.upper()}/{self.pts.len()}/{self.a}" }
    readonly func after(f: func(Int) -> Void) -> String { f(0)  return "{self.tag.upper()}/{self.pts.len()}/{self.a}" }
}
func shape(i: Int) -> Shape {
    if i % 2 == 0 { return Wide(i) }
    return Circle(i)
}
object Res {
    var n: Int
    init(i: Int) { self.n = i }
    drop { println("drop {self.n}") }
}
nocopy object Conn {
    var n: Int
    var tag: String
    init(i: Int) { self.n = i  self.tag = name(i) }
    func bump() { self.n += 1000 }
}
object Slot {
    var k: Int
    var s: Shape
    init(i: Int) { self.k = i  self.s = shape(i) }
}
object Owner {
    var k: Int
    var items: [String]
    init(i: Int) { self.k = i  self.items = [name(i), name(i + 1)] }
}
enum Pick {
    Own(Wide),
    Few(Int),
    Some(Shape),
}
func pick(i: Int) -> Pick {
    if i % 3 == 0 { return Pick.Own(Wide(i)) }
    if i % 3 == 1 { return Pick.Some(shape(i)) }
    return Pick.Few(i)
}
func pick_text(p: Pick) -> String {
    match p {
        Pick.Own(w) -> { return w.label() }
        Pick.Few(n) -> { return "few {n}" }
        Pick.Some(s) -> { return s.label() }
    }
}
"""

# kind: (element type, its constructor, its text, member of the row with a
# release that runs code or that is never copied: type, text)
KINDS = {
    "shape":  ("Shape", "shape", "%s.label()", None),
    "slot":   ("Slot", "Slot", "{%s.k}{%s.s.label()}", None),
    "owner":  ("Owner", "Owner", "{%s.k}{%s.items[1]}", None),
    "pick":   ("Pick", "pick", "pick_text(%s)", None),
    "drop":   ("Shape", "shape", "%s.label()", ("Res", "{%s.n}")),
    "nocopy": ("Shape", "shape", "%s.label()", ("Conn", "{%s.n}{%s.tag}")),
}


def text(kind, x):
    t = KINDS[kind][2]
    return '"%s"' % t.replace("%s", x) if t.startswith("{") else t.replace("%s", x)


STORE = """object Store {
    var n: Int
    var rows: [Shelf%s]
    init() { self.n = 1  self.rows = [Shelf(0), Shelf(10), Shelf(20)] }
}
"""
THREE = "[Shelf(0), Shelf(10), Shelf(20)]"
# place: (declarations, first statements of the cell, the list). @ is the
# layout of the list, and # that of a list around it.
PLACES = {
    "global": ("var rows: [Shelf@] = []\n", "rows = " + THREE, "rows"),
    "local":  ("", "var rows: [Shelf@] = " + THREE, "rows"),
    "field":  (STORE + "var g: Store = Store()\n", "g = Store()", "g.rows"),
    "handle": (STORE + "var g: shared Store = shared Store()\n", "g = shared Store()", "g.rows"),
    "unsaid": ("func made() -> [Shelf@] { return " + THREE + " }\nvar rows: [Shelf] = []\n", "rows = made()", "rows"),
    "nested": (STORE + "var tabs: [Store#] = []\n", "tabs = [Store(), Store()]", "tabs[1].rows"),
}

USES = {
    "loop":    "var i = 0\n    for x in P[1].xs {\n        call(i, F)\n        println(@x)\n        i += 1\n    }",
    "late":    "var i = 0\n    for x in P[1].xs {\n        println(@x)\n        call(i, F)\n        i += 1\n    }",
    "vector":  "var i = 0\n    for x in P[1].vs {\n        call(i, F)\n        println(@x)\n        i += 1\n    }",
    "deep":    "var i = 0\n    for x in P[1].deep.xs {\n        call(i, F)\n        println(@x)\n        i += 1\n    }",
    "named":   "val w = 1\n    var i = 0\n    for x in P[w].xs {\n        call(i, F)\n        println(@x)\n        i += 1\n    }",
    "inner":   "var i = 0\n    for x in P[1].xs {\n        println(use(x, i, F))\n        i += 1\n    }",
    "leaves":  "var i = 0\n    for x in P[1].xs {\n        call(i, F)\n        println(@x)\n        i += 1\n        if i == 2 { break }\n    }",
    "elem":    "println(use(P[1].xs[1], 0, F))",
    "shape":   "println(use_shape(P[1].s, F))",
    "method":  "println(P[1].s.after(F))",
    "row":     "println(use_row(P[1], F))",
    "part":    "println(use_part(P[1].part, F))",
    "both":    "println(use_two(P[1].s, P[0].s, F))",
}

CHANGES = {
    "none":        "",
    "elem":        "P[1].xs[i] = MK(50 + i)\n        P[1].vs[i] = MK(55 + i)\n        P[1].deep.xs[i] = MK(58)",
    "next":        "P[1].xs[2] = MK(50 + i)\n        P[1].vs[2] = MK(56)\n        P[1].deep.xs[2] = MK(57)",
    "shape":       "P[1].s = shape(70)",
    "deep":        "P[1].deep = Deep(90)",
    "row":         "P[1] = Shelf(60)",
    "other_row":   "P[0] = Shelf(60)",
    "grow":        "for k in range(20) { P.push(Shelf(100 + k)) }",
    "insert":      "P.insert(0, Shelf(200))",
    "insert_next": "P.insert(2, Shelf(200))",
    "remove_0":    "P.remove(0)",
    "remove_2":    "P.remove(2)",
    "pop":         "P.pop()",
    "reverse":     "P.reverse()",
    "remove_own":  "P.remove(1)",
    "pop_own":     "P.pop()\n        P.pop()",
    "clear":       "P.clear()",
    "assign":      "P = [Shelf(5), Shelf(6)]",
    "part":        "P[1].part = PART(80)",
    "bump":        "P[1].part.bump()",
    # the element is somewhere else when it is changed
    "insert_elem": "P.insert(0, Shelf(200))\n        P[2].xs[i] = MK(50)\n        P[2].vs[i] = MK(52)\n        P[2].deep.xs[i] = MK(53)\n        P[2].s = shape(51)",
    "insert_old":  "P.insert(0, Shelf(200))\n        P[1].xs[i] = MK(50)\n        P[1].s = shape(51)\n        P[1] = Shelf(210)",
    "insert_row":  "P.insert(1, Shelf(200))\n        P[2] = Shelf(61)",
    "remove_row":  "P.remove(0)\n        P[0] = Shelf(61)\n        P[1] = Shelf(62)",
    "grow_elem":   "for k in range(20) { P.push(Shelf(100 + k)) }\n        P[1].xs[i] = MK(50)\n        P[1].vs[i] = MK(52)\n        P[1].deep.xs[i] = MK(53)\n        P[1].s = shape(51)",
    "grow_row":    "for k in range(20) { P.push(Shelf(100 + k)) }\n        P[1] = Shelf(61)",
    "grow_clear":  "for k in range(20) { P.push(Shelf(100 + k)) }\n        P.clear()",
    "grow_own":    "for k in range(20) { P.insert(0, Shelf(100 + k)) }\n        P.remove(21)",
    "grow_part":   "for k in range(20) { P.insert(0, Shelf(100 + k)) }\n        P[21].part = PART(81)",
    "grow_bump":   "for k in range(20) { P.insert(0, Shelf(100 + k)) }\n        P[21].part.bump()",
    "shuffle":     "for k in range(9) { P.insert(0, Shelf(100 + k)) }\n        P.reverse()\n        P.remove(0)\n"
                   "        P.pop()\n        P[0].xs[i] = MK(50)\n        P[0] = Shelf(61)",
}
# The kinds that are tried in every place; the others where FEW says.
EVERYWHERE = ("shape", "drop", "nocopy")
FEW = ("global", "nested")
ENDS = ("clear", "assign", "grow_clear")
LIST_STOP = "iron: list changed while a pointer to one of its elements is in use"


def known(kind, use, change, got, want):
    """Whether columns may end so where rows end otherwise."""
    if kind == "nocopy" and use == "row":
        # (Under a type that does not say the layout the call is given a copy
        # in both, and the list that ends is named in columns before what an
        # element owns is.)
        return got[0] == -6 and got[1].endswith("change\n") and (
            got[2] == LIST_STOP or change in ENDS and want[0] == -6 and want[2] == LIST_STOP)
    # (what the blocks that ran before the stop printed)
    return (kind == "drop" and change in ENDS and got[0] == want[0] == -6 and got[1].endswith("change\n") and
            want[1].startswith(got[1]) and
            all(l.startswith("drop ") for l in want[1][len(got[1]):].splitlines()))


# of a loop: every change in the first round, and these in others too
LOOPS = ("loop", "late", "vector", "deep", "named", "inner", "leaves")
# uses that differ from `loop` in the loop alone: tried in one place
ONCE = ("late", "leaves", "deep", "named")
LATER = ("elem", "deep", "row", "insert", "grow_elem", "insert_elem", "grow_row", "remove_own", "shuffle")


def cells(kind, place):
    part = KINDS[kind][3]
    for use in USES:
        # (a method of an interface may keep the function value it is given,
        # which may not have captured the local list then)
        if (use == "part" and not part) or (use == "method" and place == "local") or (
                use in ONCE and place != "global"):
            continue
        for change in CHANGES:
            if ("part" in change and not part) or ("bump" in change and kind != "nocopy"):
                continue
            for at in (["0", "1", "all"] if use in LOOPS and change in LATER else ["0"]):
                yield use, change, at


def program(kind, place, columns):
    elem, mk, _, part = KINDS[kind]
    declared, start, lst = PLACES[place]
    layout = ", layout: soa" if columns else ""
    if "%s" in declared:
        declared = declared % layout
    fill = lambda s: s.replace("@", layout).replace("#", layout)
    p_field = "    var part: %s\n" % part[0] if part else ""
    p_init = "  self.part = %s(i)" % part[0] if part else ""
    p_text = " " + part[1].replace("%s", "r.part") if part else ""
    out = [BASE, "object Deep {\n    var n: Int\n    var xs: [%s; 3]\n"
                 "    init(i: Int) { self.n = i  self.xs = [MK(i + 7), MK(i + 8), MK(i + 9)] }\n}\n"
                 "object Shelf {\n    var n: Int\n    var xs: [%s; 3]\n    var s: Shape\n%s    var tag: String\n"
                 "    var vs: [%s; <=4]\n    var deep: Deep\n    init(i: Int) { self.n = i  self.xs = [MK(i + 1), MK(i + 2), MK(i + 3)]  "
                 "self.s = shape(i + 4)%s  self.tag = name(i)  self.vs = [MK(i + 5), MK(i + 6), MK(i + 7)]  self.deep = Deep(i) }\n}\n"
                 .replace("MK", mk) % (elem, elem, p_field, elem, p_init),
           fill(declared), 'var g_change: String = ""\nvar g_at: String = ""\n',
           "func call(i: Int, f: func(Int) -> Void) { f(i) }\n",
           "func use(x: %s, i: Int, f: func(Int) -> Void) -> String {\n    f(i)\n    return %s\n}\n" % (elem, text(kind, "x")),
           "func use_shape(s: Shape, f: func(Int) -> Void) -> String {\n    f(0)\n    return s.label()\n}\n",
           "func use_two(s: Shape, t: Shape, f: func(Int) -> Void) -> String {\n    f(0)\n    return s.label() + t.label()\n}\n",
           'func use_row(r: Shelf, f: func(Int) -> Void) -> String {\n    f(0)\n'
           '    return "{r.n}{r.s.label()}{r.tag}%s"\n}\n' % p_text]
    if part:
        out.append('func use_part(p: %s, f: func(Int) -> Void) -> String {\n    f(0)\n    return "%s"\n}\n'
                   % (part[0], part[1].replace("%s", "p")))
    shown = ('    println("rows {%s.len()}")\n    for k in range(%s.len()) {\n'
             '        println("{%s[k].n}{%s[k].s.label()}{%s[k].tag}%s")\n'
             '        for j in range(3) { println(%s + %s) }\n        for j in range(%s[k].vs.len()) { println(%s) }\n    }\n'
             % (lst, lst, lst, lst, lst, p_text.replace("r.part", lst + "[k].part"),
                text(kind, lst + "[k].xs[j]"), text(kind, lst + "[k].deep.xs[j]"), lst, text(kind, lst + "[k].vs[j]")))
    wanted = {}
    for use, change, at in cells(kind, place):
        wanted.setdefault(use, []).append((change, at))
    for use, rest in wanted.items():
        body = USES[use].replace("P[", lst + "[").replace("@x", text(kind, "x"))
        changing = ["(i: Int) {\n        if g_at != \"all\" and \"{i}\" != g_at { return }\n        println(\"change\")\n"]
        for change in dict.fromkeys(c for c, _ in rest):
            if not CHANGES[change]:
                continue
            code = CHANGES[change].replace("MK", mk).replace("PART", part[0] if part else "")
            code = code.replace("P[", lst + "[").replace("P.", lst + ".").replace("P =", lst + " =")
            changing.append('        if g_change == "%s" {\n        %s\n        }\n' % (change, code))
        changing.append("    }\n")
        # (A function of its own; for a local list a function value that
        # captures it, which is written where it is given.)
        local = not declared
        if not local:
            out.append("func change_%s" % use + "".join(changing))
        body = body.replace("F)", ("func" + "".join(changing).rstrip() if local else "change_%s" % use) + ")")
        out.append("func run_%s() {\n    %s\n    %s\n%s    %s.clear()\n}\n" % (use, fill(start), body, shown, lst))
    out.append('func main() {\n    for cell in OS.env_or("CELL", "").split(",") {\n        val w = cell.split("-")\n'
               '        println("cell {cell}")\n        g_change = w[1]\n        g_at = w[2]\n')
    for use in wanted:
        out.append('        if w[0] == "%s" { run_%s() }\n' % (use, use))
    out.append("    }\n}\n")
    return "".join(out)


def no_core():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--shard", default="1/1")
    ap.add_argument("--only", default="", help="kind_place, or part of it")
    ap.add_argument("--keep", default="", help="keep the programs in this directory")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    k, n = map(int, a.shard.split("/"))
    pairs = [(kind, place) for kind in KINDS for place in PLACES
             if kind in EVERYWHERE or place in FEW][k - 1::n]
    pairs = [p for p in pairs if a.only in "_".join(p)]
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix="columns_hold_")
    os.makedirs(work, exist_ok=True)
    valgrind = shutil.which("valgrind")

    def start(exe, cell, tool=()):
        r = subprocess.run(list(tool) + [exe], cwd=work, env=dict(os.environ, CELL=cell), preexec_fn=no_core,
                           capture_output=True, text=True, errors="replace", timeout=600)
        stop = [l for l in r.stderr.splitlines() if l.startswith("iron: ")]
        return r.returncode, r.stdout, stop[0] if stop else r.stderr[:300], r.stderr

    def pair(job):
        kind, place = job
        exes = []
        for columns in (True, False):
            stem = os.path.join(work, "%s_%s_%s" % (kind, place, "columns" if columns else "rows"))
            with open(stem + ".iron", "w") as fh:
                fh.write(program(kind, place, columns))
            r = subprocess.run([ironc, "build", "--borrow-check=off", stem + ".iron", "-o", stem + ".bin"], cwd=work,
                               capture_output=True, text=True, errors="replace", timeout=600)
            if r.returncode:
                return ["%s does not build\n%s%s" % (stem, r.stdout[-800:], r.stderr[-1500:])], 0, 0, 0
            exes.append(stem + ".bin")
        bad, runs, stops, others = [], [], 0, 0
        for cell in cells(kind, place):
            c = "-".join(cell)
            got, want = start(exes[0], c), start(exes[1], c)
            if want[0] not in (0, -6) or (want[0] and not want[2].startswith("iron: ")):
                bad.append("%s_%s %s: in rows it ends with %d %s" % (kind, place, c, want[0], want[2]))
            elif got[:3] != want[:3] and known(kind, cell[0], cell[1], got, want):
                others += 1
            elif got[:3] != want[:3]:
                bad.append("%s_%s %s: in columns exit %d %s\n  in rows exit %d %s%s" % (
                    kind, place, c, got[0], got[2], want[0], want[2],
                    "\n  (the output differs)" if got[1] != want[1] else ""))
            elif want[0]:
                stops += 1
            else:
                runs.append(c)
        if valgrind and runs:
            r = start(exes[0], ",".join(runs), (valgrind, "-q", "--error-exitcode=9", "--leak-check=full",
                                               "--errors-for-leak-kinds=definite"))
            if r[0]:
                bad.append("%s_%s: under valgrind exit %d\n%s" % (kind, place, r[0], r[3][:1500]))
        return bad, len(runs), stops, others

    try:
        bad, runs, stops, others = [], 0, 0, 0
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            for b, r, s, o in ex.map(pair, pairs):
                bad, runs, stops, others = bad + b, runs + r, stops + s, others + o
        for b in bad:
            print("FAIL " + b)
        print("columns_hold: %d programs, %d cells run and %d stop as in rows%s, %d stop as known, %d differ"
              % (len(pairs), runs, stops, "" if valgrind else " (no valgrind)", others, len(bad)))
        if bad or not runs or not stops:
            return 1
        print("columns_hold matrix OK")
        return 0
    finally:
        if not a.keep:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
