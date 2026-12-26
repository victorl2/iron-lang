#!/usr/bin/env python3
"""A handle read with `get` or `get_unchecked` leaves the list its own (#2549).

`xs.get(i)` on a list of `shared` handles gave the handle the list holds and
whoever used it released it: the object was freed while the list still
referred to it. Every use of the handle is written here for

    kinds    shared P, shared P?, weak P, shared interface value
    routes   where the list is: a local, a parameter, a global, a field, a
             list in a list, behind a handle, a var parameter, an array of
             fixed size, a bounded vector, a temporary
    getters  get and get_unchecked, at a literal and at an index that runs code

One program per kind, route and getter holds every use. Each use prints what
it read, which has to be the value the list was given, and the objects made
and dropped have to balance when its function has returned: a count too few
is a freed object (valgrind), a count too many is one that is never dropped.

Usage: matrix.py IRONC WORK_DIR [-j N] [--only TEXT] [--stride N] [--mode default|on|strict]
"""
import argparse, os, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''var made = 0
var gone = 0
interface Seen {
    readonly func seen() -> Int
}
enum State { Idle, Busy(String) }
object Inner {
    var v: Int
    init(v: Int) { self.v = v }
    func grow() { self.v += 1 }
}
object P impl Seen {
    var n: Int
    var name: String
    var items: [String]
    var inner: Inner
    var state: State
    init(n: Int) {
        self.n = n
        self.name = "a name long enough for the heap {n}"
        self.items = ["first item long enough for the heap {n}", "b"]
        self.inner = Inner(n)
        self.state = State.Busy("a state long enough for the heap {n}")
        made += 1
    }
    drop { gone += 1 }
    copy { made += 1 }
    readonly func seen() -> Int { return self.n + self.name.len() - self.name.len() }
    func bump() { self.n += 1 }
}
func at(i: Int) -> Int {
    var t: [Int] = [i]
    t.push(i + 1)
    return t[0]
}
func grow(var v: Int) { v += 1 }
'''

# kind -> (element type, element n, a use of the element `$` that is an Int)
KINDS = {
    "shared": ("shared P", "shared P({n})"),
    "optional": ("shared P?", "shared P({n})"),
    "weak": ("weak P", "own[{i}].weak()"),
    "iface": ("shared Seen", "mk({n})"),
}
KIND_DECLS = {
    "shared": "func rd(p: shared P) -> Int { return p.seen() }\n",
    "optional": '''func rd(p: shared P?) -> Int {
    if p != null { return p.seen() }
    return -1
}
''',
    "weak": '''var own: [shared P] = []
func rd(p: weak P) -> Int {
    val s = p.shared()
    if s != null { return s.seen() }
    return -1
}
''',
    "iface": '''func mk(n: Int) -> shared Seen {
    val s: Seen = P(n)
    return shared s.copy()
}
func rd(p: shared Seen) -> Int { return p.seen() }
''',
}

# Uses of G, the get, that need nothing but the type T and rd().
# (name, needs the list to be emptied under it, body)
USES = [
    ("argument", "    println(\"{rd(G)}\")\n"),
    ("argument_twice", "    println(\"{rd(G) + rd(G) - rd(G)}\")\n"),
    ("bound", "    val p = G\n    println(\"{rd(p)}\")\n    println(\"{rd(p)}\")\n"),
    ("var_replaced", "    var p = G\n    p = G\n    println(\"{rd(p)}\")\n"),
    ("pushed", "    var other: [T] = []\n    other.push(G)\n    other.push(G)\n    println(\"{rd(other[1])}\")\n"),
    ("set_element", "    var other: [T] = [G, G]\n    other[0] = G\n    other.set(1, G)\n    println(\"{rd(other.get(1))}\")\n"),
    ("kept_in_object", "    val k = Keeper(G)\n    println(\"{rd(k.p)}\")\n"),
    ("captured", "    val p = G\n    val f = func() -> Int { return rd(p) }\n    println(\"{f()}\")\n"),
    ("returned", "    println(\"{rd(handed(G))}\")\n"),
    ("unused", "    G\n    println(\"{rd(G)}\")\n"),
    ("in_loop", "    var sum = 0\n    for i in range(3) { sum += rd(G) }\n    println(\"{sum / 3}\")\n"),
    ("condition", "    if rd(G) == 7 and rd(G) < 9 { println(\"{rd(G)}\") }\n"),
    ("tuple", "    val (t, one) = (G, 1)\n    println(\"{rd(t) + one - 1}\")\n"),
    ("map_value", "    var m: Map[Int, T] = Map()\n    m.put(1, G)\n    println(\"{rd(G)}\")\n"),
    ("chosen", "    val p = match at(1) { 1 -> G  else -> G }\n    println(\"{rd(p)}\")\n"),
]
# Uses of the object behind a `shared P`.
SHARED = [
    ("field", "    println(\"{G.n}\")\n"),
    ("method", "    println(\"{G.seen()}\")\n    println(\"{G.seen()}\")\n"),
    ("text", "    println(G.name)\n"),
    ("field_method", "    println(\"{G.name.len() - 32}\")\n"),
    ("changed", "    G.bump()\n    println(\"{G.n - WAS}\")\n"),
    ("field_set", "    G.n = 7\n    G.inner.v = 7\n    G.inner.grow()\n    println(\"{G.n}\")\n"),
    ("field_text_set", "    G.name = \"another name for the heap {at(1)}\"\n    println(\"{G.n}\")\n"),
    ("var_argument", "    grow(G.inner.v)\n    println(\"{G.n}\")\n"),
    ("loop_over_part", "    for s in G.items { println(s) }\n"),
    ("matched_part", "    match G.state {\n        State.Busy(s) -> println(s)\n        State.Idle -> println(\"idle\")\n    }\n"),
    ("view_of_part", "    println(\"{G.name.bytes()[0]}\")\n"),
    ("list_of_part", "    println(G.items.get(0))\n    println(G.items[0])\n    G.items.push(\"c\")\n"),
    ("compared", "    println(\"{G == G}\")\n"),
    ("downgraded", "    val w = G.weak()\n    val s = w.shared()\n    println(\"{s != null}\")\n"),
    ("bound_field", "    val s = G.name\n    println(s)\n"),
]
SHARED_WANT = {
    "method": ["7", "7"], "text": ["a name long enough for the heap 7"], "field_method": ["1"],
    "changed": None, "loop_over_part": ["first item long enough for the heap 7", "b"],
    "matched_part": ["a state long enough for the heap 7"], "view_of_part": ["97"],
    "list_of_part": ["first item long enough for the heap 7"] * 2, "compared": None,
    "downgraded": None, "bound_field": ["a name long enough for the heap 7"],
}
IFACE = [("method", "    println(\"{G.seen()}\")\n    println(\"{G.seen()}\")\n")]
# The list is emptied while the handle is in use.
EMPTIED = [
    ("cleared_bound", "    val p = G\n    CLEAR\n    println(\"{rd(p)}\")\n"),
    ("cleared_pushed", "    var other: [T] = [G]\n    CLEAR\n    println(\"{rd(other[0])}\")\n"),
]

# route -> (how a use starts, the list as it is read, can the use empty it)
ROUTES = {
    "local": ("    var xs: [T] = LIT\n", "xs", True),
    "param": (None, "xs", False),
    "global": ("    world = LIT\n", "world", True),
    "field": ("    var b = Bag(LIT)\n", "b.xs", True),
    "nested": ("    var ll: [[T]] = [LIT]\n", "ll[0]", True),
    "nested_get": ("    var ll: [[T]] = [LIT]\n", "ll.get(0)", False),
    "handle": ("    val b = shared Bag(LIT)\n", "b.xs", True),
    "handle_get": ("    val bs: [shared Bag] = [shared Bag(LIT)]\n", "bs.get(0).xs", False),
    "shared_list": ("    val ss: [shared [T]] = [shared LIT]\n", "ss.get(0)", False),
    "var_param": (None, "xs", True),
    "fixed": ("    val xs: [T; 2] = LIT\n", "xs", False),
    "bounded": ("    var xs: [T; <=4] = LIT\n", "xs", False),
    "temporary": ("", "fresh()", False),
    "temporary_field": ("", "Bag(fresh()).xs", False),
}
GETTERS = {
    "get": ".get(1)", "get_unchecked": ".get_unchecked(1)",
    "get_code": ".get(at(1))", "get_unchecked_code": ".get_unchecked(at(1))",
}

def program(kind, route, getter):
    t, elem = KINDS[kind]
    lit = "[%s, %s]" % (elem.format(n=5, i=0), elem.format(n=7, i=1))
    start, place, empties = ROUTES[route]
    src = [PRELUDE, KIND_DECLS[kind]]
    src.append(f"object Keeper {{\n    val p: {t}\n    init(p: {t}) {{ self.p = p }}\n}}\n")
    src.append(f"object Bag {{\n    var xs: [{t}]\n    init(xs: [{t}]) {{ self.xs = xs.copy() }}\n}}\n")
    src.append(f"func handed(p: {t}) -> {t} {{ return p }}\n")
    src.append(f"func fresh() -> [{t}] {{ return {lit} }}\nvar world: [{t}] = []\n")
    uses = [(n, b, ["7"]) for n, b in USES]
    uses[2] = (*uses[2][:2], ["7", "7"])
    if kind == "shared":
        for n, b in SHARED:
            want = SHARED_WANT.get(n, ["7"])
            if n == "changed":
                # (A list that is a temporary is made anew by each read.)
                want = ["7" if route.startswith("temporary") else "8"]
                b = b.replace(" - WAS", "")
            elif n == "compared":
                want = ["false" if route.startswith("temporary") else "true"]
            elif n == "downgraded":
                want = ["false" if route.startswith("temporary") else "true"]
            uses.append((n, b, want))
    if kind == "iface":
        uses += [(n, b, ["7", "7"]) for n, b in IFACE]
    if empties:
        uses += [(n, b.replace("CLEAR", place + ".clear()"), ["7"]) for n, b in EMPTIED]
    want, main = [], []
    get = place + GETTERS[getter]
    for n, body, lines in uses:
        body = body.replace("G", get).replace("T]", t + "]").replace("[Int, T", f"[Int, {t}")
        own = f"    own = [shared P(5), shared P(7)]\n" if kind == "weak" else ""
        end = "    own.clear()\n" if kind == "weak" else ""
        if route in ("param", "var_param"):
            var = "var " if route == "var_param" else ""
            src.append(f"func in_{n}({var}xs: [{t}]) {{\n{body}}}\n")
            use = f"    var ys: [{t}] = {lit}\n    in_{n}(ys)\n"
        else:
            use = start.replace("LIT", lit).replace("T]", t + "]").replace("T;", t + ";") + body
        clear = "    world = []\n" if route == "global" else ""
        src.append(f"func use_{n}() {{\n{own}{use}{clear}}}\n")
        main.append(f'    println("{n}")\n    use_{n}()\n{end}    println("left {{made - gone}}")\n')
        want += [n] + lines + ["left 0"]
    src.append("func main() {\n" + "".join(main) + "}\n")
    return "".join(src), "\n".join(want) + "\n"

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("work")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--mode", default="default", choices=["default", "on", "strict"])
    ap.add_argument("--stride", type=int, default=1)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    jobs = [(f"{k}-{r}-{g}", *program(k, r, g)) for k in KINDS for r in ROUTES for g in GETTERS]
    jobs = [j for j in jobs if a.only in j[0]][::a.stride]
    grind = shutil.which("valgrind")
    mode = [] if a.mode == "default" else [f"--borrow-check={a.mode}"]

    def one(job):
        name, src, want = job
        path = os.path.join(a.work, name + ".iron")
        with open(path, "w") as f:
            f.write(src)
        exe = os.path.abspath(os.path.join(a.work, name + ".bin"))
        b = subprocess.run([ironc, "build", *mode, path, "-o", exe],
                           capture_output=True, text=True, timeout=300)
        if b.returncode:
            return f"{name}: does not build\n{'\n\n'.join(x for x in (b.stdout + b.stderr).split('\n\n') if 'warning[' not in x)[:1500]}"
        tool = [grind, "-q", "--error-exitcode=77", "--leak-check=full",
                "--errors-for-leak-kinds=definite"] if grind else []
        r = subprocess.run(tool + [exe], capture_output=True, text=True, timeout=300)
        os.remove(exe)
        if r.returncode or r.stdout != want:
            got, exp = r.stdout.split("\n"), want.split("\n")
            i = next((i for i, (x, y) in enumerate(zip(got, exp)) if x != y), min(len(got), len(exp)))
            use = next((x for x in reversed(exp[:i + 1]) if x in main_names), "?")
            return (f"{name}: exit {r.returncode}, line {i + 1} in {use}: got {got[i:i + 2]}, want {exp[i:i + 2]}\n"
                    + "\n".join(r.stderr.split("\n")[:8]))
        return None

    main_names = {n for n, *_ in USES + SHARED + IFACE + EMPTIED}
    with ThreadPoolExecutor(a.j) as pool:
        bad = [x for x in pool.map(one, jobs) if x]
    for x in bad:
        print("FAIL", x)
    if bad or not jobs:
        print(f"list_get_handle_matrix: {len(bad)} of {len(jobs)} programs failed")
        return 1
    print(f"list_get_handle_matrix OK ({len(jobs)} programs{'' if grind else ', no valgrind'})")
    return 0

sys.exit(main())
