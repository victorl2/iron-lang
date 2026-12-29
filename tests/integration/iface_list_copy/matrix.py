#!/usr/bin/env python3
"""copy() of a list of interface values through a second value of the list (#2970).

A parameter taken by value, the variable of a `for` loop and a list in either
share the arrays of a list with the list itself and have counts of their own.
Each program changes the list under such a value (another implementor for an
element, a push that fits, reverse), then copies through the value, and is
compared with a model: the copy holds what the positions the value reaches
hold at that moment. The copy is then changed (set, remove, push), which it
would not survive with counts or slots that do not match its order index.

    ways     how the value that is copied is reached
    kinds    what the implementors are: Strings, a `drop` block, one that is
             kept behind a pointer, a `copy` block, lists of lists
    changes  the named ones below and random sequences (fixed seed)

One program per way and kind, every change in it, built by default and with
--release and run under valgrind when it is there. The STOPS are lists that a
`copy` block of an element changes while they are copied: the program stops
at the pin, whether the list or a second value of it is copied. The change
of a list in an object that a call was lent stops too (#2876). The way
`lent` gives the loop variable to a call after the change: what the call
records of the elements it reads is by the order index as well.

Usage: matrix.py IRONC WORK_DIR [-j N] [--only TEXT]
"""
import argparse, os, random, re, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

KINDS = {
    "plain": ("", "", ""),
    "drop": ("    drop { drops = drops + 1 }\n", "", ""),
    "large": ("", "    var b: Int\n    var c: Int\n    var d: Int\n    var e: [Int]\n",
              "        self.b = 1\n        self.c = 2\n        self.d = 3\n        self.e = [1, 2]\n"),
    "copy": ("    copy { copies = copies + 1 }\n", "", ""),
    "rows": ("", "    var rows: [[Int]]\n", "        self.rows = [[i, 2], [3, 4, 5]]\n"),
}

def types(kind):
    block, fields, inits = KINDS[kind]
    return f'''var drops = 0
var copies = 0
func text(i: Int) -> String {{ return "element number {{i}} long enough for the heap" }}
interface Shape {{
    readonly func show() -> String
}}
object Circle impl Shape {{
    var tag: String
    init(i: Int) {{ self.tag = text(i) }}
{block}    readonly func show() -> String {{ return "c {{self.tag}}" }}
}}
object Wide impl Shape {{
    var tag: String
    var a: Int
{fields}    init(i: Int) {{
        self.tag = text(i)
        self.a = i
{inits}    }}
{block}    readonly func show() -> String {{ return "w {{self.a}} {{self.tag}}" }}
}}
object Dot impl Shape {{
    var a: Int
    init(i: Int) {{ self.a = i }}
    readonly func show() -> String {{ return "d {{self.a}}" }}
}}
object Holder {{
    var shapes: [Shape]
    init() {{ self.shapes = [] }}
}}
var other: [[Int]] = [[1], [2]]
func touch() {{ other[0][0] = other[0][0] + 1 }}
func dump(ys: [Shape]) {{
    for y in ys {{ println(y.show()) }}
    println("--")
}}
'''

def make(e): return "%s(%d)" % ({"c": "Circle", "w": "Wide", "d": "Dot"}[e[0]], e[1])
def shown(e):
    t = f"element number {e[1]} long enough for the heap"
    return {"c": f"c {t}", "w": f"w {e[1]} {t}", "d": f"d {e[1]}"}[e[0]]

START = [("w", 1), ("c", 2), ("w", 3), ("w", 4), ("c", 5)]
CHANGES = {
    "none": [], "same": [("set", 0, ("w", 9))],
    "first": [("set", 0, ("c", 9))], "last": [("set", 4, ("w", 9))],
    "middle": [("set", 2, ("c", 9))], "new_impl": [("set", 3, ("d", 9))],
    "swap": [("set", 0, ("c", 8)), ("set", 1, ("w", 9))],
    "empties_one": [("set", 1, ("w", 8)), ("set", 4, ("w", 9))],
    "all": [("set", i, ("c", 20 + i)) for i in range(5)],
    "push_then_set": [("push", ("c", 8)), ("set", 0, ("c", 9))],
    "push_fills_slot": [("push", ("w", 8)), ("set", 0, ("c", 9))],
    "reverse_then_set": [("rev",), ("set", 0, ("w", 9)), ("set", 1, ("d", 7))],
}

def random_changes(rng):
    ops, n, serial = [], len(START), 30
    for _ in range(rng.randint(2, 7)):
        serial += 1
        value = (rng.choice("cwd"), serial)
        kind = rng.choice(["set"] * 5 + ["push", "rev"])
        if kind == "push" and n < 7:
            n += 1
            ops.append(("push", value))
        elif kind == "rev":
            ops.append(("rev",))
        else:
            ops.append(("set", rng.randrange(n), value))
    return ops

def code(ops, place):
    return "".join("    " + {"set": lambda o: f"{place}[{o[1]}] = {make(o[2])}",
                             "push": lambda o: f"{place}.push({make(o[1])})",
                             "rev": lambda o: f"{place}.reverse()"}[o[0]](o) + "\n" for o in ops)

def apply(ops, at):
    for o in ops:
        if o[0] == "set": at[o[1]] = o[2]
        elif o[0] == "push": at.append(o[1])
        else: at.reverse()

# way -> (place of the list, declarations of a cell, statements that make `c`)
LIST = "hs[0].shapes"
WAYS = {
    "list": (LIST, "func take{n}(s: [Shape]) -> [Shape] {{\n    change{n}()\n    return s.copy()\n}}\n",
             "    var c = take{n}(hs[0].shapes)\n    after{n}(c)\n"),
    "lent": (LIST, "func take{n}(h: Holder) {{\n    touch()\n    var c = h.shapes.copy()\n    after{n}(c)\n}}\n",
             "    for h in hs {{\n        change{n}()\n        take{n}(h)\n    }}\n"),
    "nested": ("ll[0]", "func take{n}(s: [[Shape]]) -> [[Shape]] {{\n    change{n}()\n    return s.copy()\n}}\n",
               "    var c = take{n}(ll)\n    after{n}(c[0])\n"),
    "loop": (LIST, "", "    for h in hs {{\n        change{n}()\n        var c = h.shapes.copy()\n        after{n}(c)\n    }}\n"),
    "loop_holder": (LIST, "", "    for h in hs {{\n        change{n}()\n        var c = h.copy()\n        after{n}(c.shapes)\n    }}\n"),
    "local": (LIST, "func take{n}(s: [Shape]) {{\n    change{n}()\n    var c = s.copy()\n    after{n}(c)\n}}\n",
              "    take{n}(hs[0].shapes)\n"),
}

def program(way, kind):
    place, decl, run = WAYS[way]
    rng = random.Random(f"{way} {kind}")
    cells = list(CHANGES.values()) + [random_changes(rng) for _ in range(12)]
    src, main, want = [types(kind), "var hs: [Holder] = [Holder()]\nvar ll: [[Shape]] = [[]]\n"], [], []
    fresh = "[" + ", ".join(make(e) for e in START) + "]"
    for n, ops in enumerate(cells):
        at = list(START)
        apply(ops, at)
        # A list in a list is read where it lies: a push shows too.
        copy = list(at) if way == "nested" else at[:len(START)]
        src.append(f"func change{n}() {{\n{code(ops, place)}}}\n")
        src.append(decl.format(n=n))
        # The copy is changed on its own: neither list may see the other.
        then = [("set", 1, ("d", 50)), ("set", 3, ("w", 51)), ("push", ("c", 52)), ("set", 0, ("c", 53))]
        src.append(f"func after{n}(var c: [Shape]) {{\n    dump(c)\n{code(then, 'c')}"
                   f"    val gone = c.remove(2)\n    println(gone.show())\n    dump(c)\n    dump(c.copy())\n}}\n")
        src.append(f'func cell{n}() {{\n    println("cell {n}")\n    {place} = {fresh}\n{run.format(n=n)}    dump({place})\n}}\n')
        main.append(f"    cell{n}()\n")
        want.append(f"cell {n}")
        want += [shown(e) for e in copy] + ["--"]
        apply(then, copy)
        want.append(shown(copy.pop(2)))
        want += ([shown(e) for e in copy] + ["--"]) * 2 + [shown(e) for e in at] + ["--"]
    src.append("func main() {\n" + "".join(main) + "}\n")
    return "".join(src), "\n".join(want) + "\n"

STOPS = {
    "ahead": "xs[2] = Circle(9)",
    "ahead_other_kind": "xs[3] = Wide(9)",
    "new_impl": "xs[2] = Dot(9)",
}

def stop_program(change, lent, before):
    src = types("plain").replace("object Circle impl", "var armed = false\nobject Circle impl", 1)
    src = src.replace("    init(i: Int) { self.tag = text(i) }\n", "    init(i: Int) { self.tag = text(i) }\n    copy { hit() }\n", 1)
    src = src.replace("        self.a = i\n    }\n", "        self.a = i\n    }\n    copy { hit() }\n", 1)
    src += ("var xs: [Shape] = [Wide(1), Circle(2), Wide(3), Circle(4)]\n"
            f"func hit() {{\n    if armed {{\n        armed = false\n        {STOPS[change]}\n    }}\n}}\n"
            f"func before() {{ {'xs[0] = Circle(7)' if before else ''} }}\n")
    if lent:
        src += ("func take(s: [Shape]) {\n    before()\n    armed = true\n    val c = s.copy()\n    dump(c)\n}\n"
                "func main() { take(xs) }\n")
    else:
        src += "func main() {\n    before()\n    armed = true\n    val c = xs.copy()\n    dump(c)\n}\n"
    return src

HOLDER_STOP = types("plain") + """var hs: [Holder] = [Holder()]
func change() { hs[0].shapes[1] = Circle(9) }
func take(s: Holder) -> Holder {
    change()
    return s.copy()
}
func main() {
    hs[0].shapes = [Wide(1), Wide(2)]
    val c = take(hs[0])
    dump(c.shapes)
}
"""
PIN = "list changed while a pointer to one of its elements"
IN_USE = "a value that is in use was changed"

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("work")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    jobs = [(f"{w}_{k}", *program(w, k)) for w in WAYS for k in KINDS]
    jobs += [(f"stop_{c}_{'lent' if l else 'itself'}{'_after' if b else ''}", stop_program(c, l, b), None)
             for c in STOPS for l in (False, True) for b in (False, True)]
    jobs.append(("stop_holder_lent", HOLDER_STOP, None))
    jobs = [j for j in jobs if a.only in j[0]]
    grind = shutil.which("valgrind")

    def one(job):
        name, src, want = job
        path = os.path.join(a.work, name + ".iron")
        with open(path, "w") as f:
            f.write(src)
        for flavor in ("", "--release"):
            exe = os.path.abspath(os.path.join(a.work, name + flavor + ".bin"))
            b = subprocess.run([ironc, "build", "--borrow-check=off", *([flavor] if flavor else []), path, "-o", exe],
                               capture_output=True, text=True, timeout=300)
            if b.returncode:
                return f"{name} {flavor}: does not build\n{(b.stdout + b.stderr)[:1500]}"
            tool = [grind, "-q", "--error-exitcode=77"] if grind else []
            if grind and want is not None:
                tool += ["--leak-check=full", "--errors-for-leak-kinds=definite"]
            r = subprocess.run(tool + [exe], capture_output=True, text=True, timeout=300)
            if re.search(r"Invalid (read|write|free)|uninitialised", r.stderr):
                return f"{name} {flavor}: memory error\n{r.stderr[:1500]}"
            if want is None:
                if r.returncode in (0, 77) or (IN_USE if name == "stop_holder_lent" else PIN) not in r.stderr:
                    return f"{name} {flavor}: not stopped (exit {r.returncode})\n{r.stdout[:600]}{r.stderr[:600]}"
            elif r.returncode or r.stdout != want:
                got, exp = r.stdout.split("\n"), want.split("\n")
                at = next((i for i, (x, y) in enumerate(zip(got, exp)) if x != y), min(len(got), len(exp)))
                return (f"{name} {flavor}: exit {r.returncode}, line {at + 1}\n  got  {got[at:at + 3]}\n"
                        f"  want {exp[at:at + 3]}\n{r.stderr[:1000]}")
        return None

    with ThreadPoolExecutor(a.j) as pool:
        bad = [x for x in pool.map(one, jobs) if x]
    for x in bad:
        print("FAIL", x)
    if bad or not jobs:
        print(f"iface_list_copy_matrix: {len(bad)} of {len(jobs)} programs failed")
        return 1
    print(f"iface_list_copy_matrix OK ({len(jobs)} programs, two builds each{'' if grind else ', no valgrind'})")
    return 0

sys.exit(main())
