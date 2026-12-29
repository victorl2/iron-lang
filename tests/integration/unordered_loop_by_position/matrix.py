#!/usr/bin/env python3
"""A `for` loop over an `[I, unordered]` list whose elements the program
changes by position under an `[I]` name (#2286).

An unordered list has no positions under its own name (E0329) but can have an
`[I]` name as well. An element is then given another implementor, or changed
where it lies, while the loop runs or after the loop's list value was taken.
The loop visits the positions the list has when it starts, grouped by
implementor, each once, and otherwise reads as a loop over an `[I]` list.

That is the comparison made here. Each program is written twice: over an
unordered list, and over an `[I]` list whose elements are already grouped,
with the positions of the changes moved along. Both must print the same and
end the same way, a stop with its message included, and neither may read
freed memory or lose any (valgrind, when it is there).

    kinds    what the implementors are
    routes   which name the loop has the list by and which one the change has
    bodies   what the round is: straight, branches, ways out, a match, a
             function that is lent the variable, a loop in the loop
    changes  what one round, or the code before the loop, does to the list

One program per kind, route and body has every change in it; a change that
stops the program has a program of its own.

Usage: matrix.py IRONC WORK_DIR [-j N] [--only TEXT] [--stride N]
"""
import argparse, os, re, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

KINDS = {
    "plain": ("", "", ""),
    "drop": ("    drop { drops = drops + 1 }\n", "", ""),
    "large": ("", "    var b: Int\n    var c: Int\n    var d: Int\n    var e: [Int]\n",
              "        self.b = 1\n        self.c = 2\n        self.d = 3\n        self.e = [1, 2]\n"),
    "rows": ("", "    var rows: [[Int]]\n", "        self.rows = [[i, 2], [3, 4, 5]]\n"),
}

def types(kind, unordered):
    block, fields, inits = KINDS[kind]
    attr = ", unordered" if unordered else ""
    return f'''var drops = 0
func text(i: Int) -> String {{ return "element number {{i}} long enough for the heap" }}
interface Shape {{
    readonly func show() -> String
    readonly func size() -> Int
    func bump()
}}
object Circle impl Shape {{
    var tag: String
    init(i: Int) {{ self.tag = text(i) }}
{block}    readonly func show() -> String {{ return "c {{self.tag}}" }}
    readonly func size() -> Int {{ return self.tag.len() }}
    func bump() {{ self.tag = "{{self.tag}} bumped" }}
}}
object Dot impl Shape {{
    var a: Int
    init(i: Int) {{ self.a = i }}
    readonly func show() -> String {{ return "d {{self.a}}" }}
    readonly func size() -> Int {{ return self.a }}
    func bump() {{ self.a = self.a + 1000 }}
}}
object Wide impl Shape {{
    var tag: String
    var a: Int
{fields}    init(i: Int) {{
        self.tag = text(i)
        self.a = i
{inits}    }}
{block}    readonly func show() -> String {{ return "w {{self.a}} {{self.tag}}" }}
    readonly func size() -> Int {{ return self.a + self.tag.len() }}
    func bump() {{
        self.a = self.a + 1000
        self.tag = "{{self.tag}} bumped"
    }}
}}
object Holder {{
    var shapes: [Shape{attr}]
    init() {{ self.shapes = [] }}
}}
var turn = 0
func show_after(s: Shape, f: func() -> Void) {{
    println("  lent {{s.show()}}")
    f()
    println("  kept {{s.show()}}")
}}
'''

MAKE = {"c": "Circle", "d": "Dot", "w": "Wide"}
START = [("w", 1), ("c", 2), ("d", 3), ("w", 4), ("c", 5), ("w", 6)]
# The positions in the order the loop visits them.
ORDER = sorted(range(len(START)), key=lambda p: START[p][0])

# The round (0 is before the loop) -> the changes made then.
CHANGES = {
    "none": {},
    "own": {1: [("set", 1, "w")], 3: [("set", 2, "c")], 4: [("set", 0, "d")]},
    "own_same_kind": {1: [("set", 1, "c")], 4: [("set", 0, "w")]},
    "ahead": {1: [("set", 0, "c"), ("set", 5, "d")]},
    "all": {2: [("set", p, "cdw"[p % 3]) for p in range(6)]},
    "behind": {4: [("set", 1, "w"), ("set", 4, "w")]},
    "empties": {1: [("set", 0, "c"), ("set", 3, "c"), ("set", 5, "c")]},
    "back_and_forth": {1: [("set", 0, "c"), ("set", 0, "w")], 2: [("set", 0, "d"), ("set", 3, "w")]},
    "bump_own": {1: [("bump", 1)], 3: [("bump", 2)], 4: [("bump", 0)]},
    "bump_ahead": {1: [("bump", p) for p in (4, 2, 0, 5)]},
    "bump_then_set": {4: [("bump", 0), ("set", 0, "c"), ("bump", 0)]},
    "method_set": {1: [("method", 0, "c")], 2: [("method", 4, "w")]},
}
STOPS = {
    "push_grows": {2: [("push", "w", 40)]},
    "remove": {1: [("remove", 0)]},
    "pop": {1: [("pop",)]},
    "clear": {1: [("clear",)]},
}
EARLY = {
    "early_set": {0: [("set", 0, "c"), ("set", 3, "d")]},
    "early_push_set": {0: [("push", "w", 1), ("set", 0, "c")]},
    "early_all": {0: [("set", p, "wcd"[p % 3]) for p in range(6)], 2: [("set", 1, "c")]},
}

BODIES = {
    "straight": "        println(x.show())\n        step{n}()\n        println(x.show())\n",
    "branch": "        if x.size() > 3 {{ println(x.show()) }}\n        step{n}()\n"
              "        if x.size() > 1000 {{ println(\"big {{x.show()}}\") }} else {{ println(x.show()) }}\n",
    "leave": "        step{n}()\n        println(x.show())\n        if turn == 5 {{ break }}\n",
    "skip": "        step{n}()\n        if turn == 2 {{ continue }}\n        println(x.show())\n",
    "return": "        step{n}()\n        println(x.show())\n        if turn == 4 {{ return }}\n",
    "match": "        match x {{\n            Circle(c) -> {{\n                step{n}()\n                println(\"circle {{c.tag}}\")\n            }}\n"
             "            Wide(w) -> {{\n                step{n}()\n                println(\"wide {{w.a}} {{w.tag}}\")\n            }}\n"
             "            Dot(d) -> {{\n                step{n}()\n                println(\"dot {{d.a}}\")\n            }}\n        }}\n",
    "lend": "        show_after(x, step{n})\n        println(x.show())\n",
    "inner": "        step{n}()\n        var sum = 0\n        for y in {again} {{ sum += y.size() }}\n        println(\"{{x.show()}} {{sum}}\")\n",
    "defer": "        defer println(\"end {{x.show()}}\")\n        step{n}()\n",
}

# route -> (declarations, the list the loop names, the function the loop is
# in, its call, the list the changes are given)
ROUTES = {
    # An unordered list given to a `[Shape]` parameter.
    "global": ("var xs: [Shape{attr}] = []\n", "xs", "", "", "xs"),
    # A `[Shape]` list that the loop has as an unordered one.
    "ordered": ("var xs: [Shape] = []\n", "ys", "ys: [Shape{attr}]", "xs", "xs"),
    "value": ("var xs: [Shape{attr}] = []\n", "ys", "ys: [Shape{attr}]", "xs", "xs"),
    "field": ("var h: Holder = Holder()\n", "h.shapes", "", "", "h.shapes"),
    "element": ("var hs: [Holder] = [Holder()]\n", "hs[0].shapes", "", "", "hs[0].shapes"),
}

def ops_code(ops, at, serial):
    out = []
    for o in ops:
        serial[0] += 1
        v = lambda k: f"{MAKE[k]}({100 + serial[0]})"
        if o[0] == "set": out.append(f"        l[{at(o[1])}] = {v(o[2])}\n")
        elif o[0] == "method": out.append(f"        l.set({at(o[1])}, {v(o[2])})\n")
        elif o[0] == "bump": out.append(f"        l[{at(o[1])}].bump()\n")
        elif o[0] == "push": out.append(f"        for i in range({o[2]}) {{ l.push({v(o[1])}) }}\n")
        elif o[0] == "remove": out.append(f"        val gone = l.remove({at(o[1])})\n        println(gone.show())\n")
        elif o[0] == "pop": out.append("        val gone = l.pop()\n        println(gone.show())\n")
        else: out.append("        l.clear()\n")
    return "".join(out)

def early_order(change):
    """The order of the positions when the loop starts."""
    kinds = [k for k, _ in START]
    for o in change.get(0, []):
        if o[0] == "set": kinds[o[1]] = o[2]
    return sorted(range(len(START)), key=lambda p: kinds[p])

def program(kind, route, body, changes, unordered):
    decl, named, params, args, target = ROUTES[route]
    attr = ", unordered" if unordered else ""
    src = [types(kind, unordered), decl.format(attr=attr)]
    main = []
    for n, change in enumerate(changes):
        order = early_order(change)
        at = (lambda p: p) if unordered else order.index
        start = START if unordered else [START[p] for p in order]
        serial = [0]
        src.append(f"func change{n}(var l: [Shape]) {{\n    turn = turn + 1\n" +
                   "".join(f"    if turn == {r} {{\n{ops_code(ops, at, serial)}    }}\n" for r, ops in change.items() if r) +
                   "}\n")
        if 0 in change:
            src.append(f"func early{n}(var l: [Shape]) {{\n{ops_code(change[0], at, serial)}}}\n")
        src.append(f"func step{n}() {{ change{n}({target}) }}\n")
        first = f"    early{n}({target})\n" if 0 in change else ""
        src.append(f"func walk{n}({params.format(attr=attr)}) {{\n    turn = 0\n{first}    for x in {named} {{\n"
                   + BODIES[body].format(n=n, again=named) + "    }\n}\n")
        # The last element is pushed, so that one more fits.
        fresh = "[" + ", ".join(f"{MAKE[k]}({i})" for k, i in start[:-1]) + "]"
        fresh += f"\n    {target}.push({MAKE[start[-1][0]]}({start[-1][1]}))"
        src.append(f"func cell{n}() {{\n    println(\"cell {n}\")\n    {target} = {fresh}\n    walk{n}({args})\n"
                   f"    var sum = 0\n    for y in {target} {{ sum += y.size() }}\n    println(\"{{sum}} {{{target}.len()}}\")\n}}\n")
        main.append(f"    cell{n}()\n")
    src.append("func main() {\n" + "".join(main) + "    println(\"{drops}\")\n}\n")
    return "".join(src)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("work")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--stride", type=int, default=1)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    jobs = []
    for k in KINDS:
        for r in ROUTES:
            for b in BODIES:
                many = list(CHANGES.values())
                # A round that lends the variable stops where the element is
                # changed under the call: one program for each of these.
                alone = {c: v for c, v in CHANGES.items() if c.startswith("bump") and b in ("lend", "match")}
                # A push that fits goes on under a pinned list in a program
                # that lends no element by address (`bump`), so it has one
                # of its own too.
                early = EARLY if r in ("value", "ordered") else {}
                many += [v for c, v in early.items() if c != "early_push_set"]
                alone.update({c: v for c, v in early.items() if c == "early_push_set"})
                jobs.append((f"{k}_{r}_{b}", (k, r, b, [c for c in many if c not in alone.values()])))
                jobs += [(f"{k}_{r}_{b}_{c}", (k, r, b, [v])) for c, v in alone.items()]
                if b == "straight" and k in ("plain", "large"):
                    jobs += [(f"{k}_{r}_{b}_stop_{c}", (k, r, b, [v])) for c, v in STOPS.items()]
    jobs = [j for j in jobs if a.only in j[0]][::a.stride]
    grind = shutil.which("valgrind")

    def run(name, flavor, src):
        path = os.path.join(a.work, name + ".iron")
        with open(path, "w") as f:
            f.write(src)
        exe = os.path.abspath(os.path.join(a.work, name + flavor + ".bin"))
        b = subprocess.run([ironc, "build", "--borrow-check=off", *([flavor] if flavor else []), path, "-o", exe],
                           capture_output=True, text=True, timeout=600)
        if b.returncode:
            return None, f"does not build\n{(b.stdout + b.stderr)[:1500]}"
        tool = [grind, "-q", "--leak-check=full", "--errors-for-leak-kinds=definite"] if grind else []
        r = subprocess.run(tool + [exe], capture_output=True, text=True, timeout=600)
        # On Windows the compiler writes NAME.bin.exe.
        for made in (exe, exe + ".exe"):
            if os.path.exists(made):
                os.remove(made)
        if re.search(r"Invalid (read|write|free)|uninitialised", r.stderr):
            return None, f"memory error\n{r.stdout[-300:]}{r.stderr[:1500]}"
        if r.returncode == 0 and "definitely lost" in r.stderr:
            return None, f"memory lost\n{r.stderr[:1500]}"
        said = [re.sub(r"\S*\.iron:\d+(:\d+)?", "", l) for l in r.stderr.split("\n")
                if l and not l.startswith("==") and not l.startswith("  ")]
        return (r.returncode, r.stdout, said[:1]), None

    def one(job):
        name, cell = job
        bad = []
        want, err = run(name + "_twin", "", program(*cell, False))
        if err: return [f"{name}: the [Shape] twin: {err}"]
        for flavor in ("", "--release"):
            got, err = run(name, flavor, program(*cell, True))
            if err: bad.append(f"{name} {flavor}: {err}"); continue
            stops = "_stop_" in name
            if got != want or (got[0] == 0) == stops and stops:
                g, w = got[1].split("\n"), want[1].split("\n")
                at = next((i for i, (x, y) in enumerate(zip(g, w)) if x != y), min(len(g), len(w)))
                bad.append(f"{name} {flavor}: exit {got[0]} {got[2]}, twin {want[0]} {want[2]}, line {at + 1}\n"
                           f"  got  {g[max(0, at - 1):at + 3]}\n  want {w[max(0, at - 1):at + 3]}")
            elif got[0] != 0 and not stops and "_bump_" not in name:
                bad.append(f"{name} {flavor}: stops, and so does its twin: {got[2]}")
            elif got[0] != 0 and not stops:
                stopped.append(name)
        return bad

    stopped = []
    with ThreadPoolExecutor(a.j) as pool:
        bad = [x for xs in pool.map(one, jobs) for x in xs]
    for x in bad:
        print("FAIL", x)
    print("stopped, as the twin:", " ".join(sorted(set(stopped))) or "none")
    if bad or not jobs:
        print(f"unordered_loop_by_position: {len(bad)} failures in {len(jobs)} programs")
        return 1
    print(f"unordered_loop_by_position OK ({len(jobs)} programs, two builds each, and their twins{'' if grind else ', no valgrind'})")
    return 0

sys.exit(main())
