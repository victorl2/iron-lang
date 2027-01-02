#!/usr/bin/env python3
"""A call that reads an interface value by value, where the value is behind a
pointer or is what a map lends to a loop (#4346).

The hold of a lent value records what the value owns, so that a method that
writes inside a list of it where it is kept stops the program. It was taken
for a value with a place of its own (a global, a field, an element). Nothing
was taken for the value in a `Box[Shape]`, for an interface value in a field
behind `unwrap()`, and for the variable of a loop over a map, or a part of
it: the callee read a mix of the value before and after the write, or what
had been freed.

One program for each place and kind of implementor; the change made under
the call and the call itself are named by its arguments. The places that
were held before (global, field, get, list_loop) stand beside the new ones.
(`m.get(k).number()` changes a copy of the value, #1832: a number changed
there is no test of the hold.)

  right    the callee reads the value as it was at the call
  changed  `a value that is in use was changed`
  pinned   `list changed while a pointer to one of its elements is in use`
  ended    the release of a part with a `drop` block under the call stops

  places.py IRONC WORKDIR [-j N] [--only TEXT] [--valgrind]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

MESSAGES = {"changed": "iron: a value that is in use was changed",
            "pinned": "iron: list changed while a pointer to one of its elements is in use",
            "ended": "iron: "}

KINDS = {"small": ("", "", ""),
         "large": ("".join("    var w%d: Int\n" % i for i in range(24)),
                   "".join("        self.w%d = 0\n" % i for i in range(24)), ""),
         "drop": ("", "", "    drop { gone += 1 }\n")}

# The calls. @S is the interface value, @H the object that holds it.
USES = {"method": "@S.slow()", "argument": "through(@S)", "later": "@S.plus(poke())",
        "optional": "maybe(@S)", "beside": "two(@S, 0)", "holder": "holder(@H)"}
POINTER = ("method", "later")           # what a pointer to an interface value can be given to
VALUE = ("method", "argument", "later", "optional", "beside")

MAP_LOOP = "    for (k, s) in g {\n@U    }\n"


class Place:
    def __init__(self, decl, shape, path, changes, setup="", loop="@U", uses=VALUE, holder=None, other=False):
        self.other = other                  # what is changed is another value
        self.decl, self.shape, self.path, self.changes = decl, shape, path, changes
        self.setup, self.loop, self.holder = setup, loop, holder
        self.uses = uses + (("holder",) if holder else ())


# The changes each place adds to those of WRITES: (name, statement, want).
PLACES = {
    "global": Place("var g: Shape = Circle(3)", "g", "g", [("replace", "g = Circle(8)", "right")]),
    "field": Place("var g = Hold(3)", "g.s", "g", [("replace", "g.repl()", "right")]),
    "get": Place("var g = Map[Int, Shape]()", "g.get(1)", "g.get(1)",
                 [("put", "g.put(1, Circle(8))", "pinned"), ("clear", "g.clear()", "pinned")],
                 setup="    g.put(1, Circle(3))\n"),
    "list_loop": Place("var g: [Shape] = [Circle(3)]", "s", "g[0]", [("replace", "g[0] = Circle(8)", "right")],
                       loop="    for s in g {\n@U    }\n"),
    "box": Place("var g = Box[Shape](Circle(3))", "g.unwrap()", "g.unwrap()",
                 [("box", "g = Box[Shape](Circle(8))", "right")], uses=POINTER),
    "box_pointer": Place("var g = Box[Shape](Circle(3))", "p", "g.unwrap()",
                         [("box", "g = Box[Shape](Circle(8))", "right")],
                         setup="    val p = g.unwrap()\n", uses=POINTER),
    "box_field": Place("object W {\n    var b: Box[Shape]\n    init() { self.b = Box[Shape](Circle(3)) }\n}\n"
                       "var g = W()", "g.b.unwrap()", "g.b.unwrap()",
                       [("box", "g.b = Box[Shape](Circle(8))", "right")], uses=POINTER),
    "box_element": Place("var g: [Box[Shape]] = []", "g[0].unwrap()", "g[0].unwrap()", [],
                         setup="    g.push(Box[Shape](Circle(3)))\n", uses=POINTER),
    "pointer": Place("var g: Shape = Circle(3)", "p", "g", [("replace", "g = Circle(8)", "right")],
                     setup="    val p = Ptr.of(g)\n", uses=POINTER),
    "checked_pointer": Place("var g = Hold(3)", "g.at()", "g", [("replace", "g.repl()", "right")], uses=POINTER),
    "box_holder": Place("var g = Box[Hold](Hold(3))", "g.unwrap().s", "g.unwrap()",
                        [("replace", "g.unwrap().repl()", "right"), ("box", "g = Box[Hold](Hold(8))", "right")]),
    "pointer_holder": Place("var g = Hold(3)", "p.s", "g", [("replace", "g.repl()", "right")],
                            setup="    val p = Ptr.of(g)\n"),
    "map_loop": Place("var g = Map[Int, Shape]()", "s", "g.get(1)",
                      [("put", "g.put(1, Circle(8))", "pinned"), ("clear", "g.clear()", "pinned")],
                      setup="    g.put(1, Circle(3))\n", loop=MAP_LOOP),
    "map_loop_field": Place("object W {\n    var m: Map[Int, Shape]\n    init() { self.m = Map[Int, Shape]() }\n}\n"
                            "var g = W()", "s", "g.m.get(1)", [("put", "g.m.put(1, Circle(8))", "pinned")],
                            setup="    g.m.put(1, Circle(3))\n", loop=MAP_LOOP.replace("in g", "in g.m")),
    "map_loop_holder": Place("var g = Map[Int, Hold]()", "s.s", "g.get(1)",
                             [("put", "g.put(1, Hold(8))", "pinned")],
                             setup="    g.put(1, Hold(3))\n", loop=MAP_LOOP, holder="s"),
    "map_loop_element": Place("var g = Map[Int, [Shape]]()", "s[0]", "g.get(1)[0]",
                              [("put", "g.put(1, [Circle(8)])", "pinned")],
                              setup="    g.put(1, [Circle(3)])\n", loop=MAP_LOOP),
    "map_loop_inner": Place("var g = Map[Int, [Shape]]()", "s", "g.get(1)[0]", [],
                            setup="    g.put(1, [Circle(3)])\n",
                            loop="    for (k, l) in g {\n        for s in l {\n@U        }\n    }\n"),
    "map_loop_own": Place("var g = Hold(8)", "s", "g", [],
                          setup="    var m = Map[Int, Shape]()\n    m.put(1, Circle(3))\n",
                          loop=MAP_LOOP.replace("in g", "in m"), other=True),
}

# What every place is changed by, under the call.
WRITES = [("nothing", "seen += 1", "right"), ("number", "@P.number()", "right"),
          ("element", "@P.write()", "changed"), ("grow", "@P.grow()", "pinned")]


def changes(place):
    p = PLACES[place]
    return [(n, s.replace("@P", p.path), "right" if p.other else w) for n, s, w in WRITES] + p.changes


def program(place, kind):
    p = PLACES[place]
    fields, inits, drop = KINDS[kind]
    arms = "".join("    if change == %d { %s }\n" % (i, s) for i, (_, s, _) in enumerate(changes(place)))
    calls = "".join("        if use == %d { println(\"B {%s}\") }\n" %
                    (i, USES[u].replace("@S", p.shape).replace("@H", p.holder or ""))
                    for i, u in enumerate(p.uses))
    return f"""interface Shape {{
    readonly func total() -> Int
    readonly func slow() -> Int
    readonly func plus(n: Int) -> Int
    func number()
    func write()
    func grow()
}}
object Circle impl Shape {{
    var r: Int
    var xs: [Int]
{fields}    init(r: Int) {{
        self.r = r
        self.xs = [r, r + 1]
{inits}    }}
{drop}    readonly func total() -> Int {{ return self.r * 1000 + self.xs[0] * 10 + self.xs.len() }}
    readonly func slow() -> Int {{ return self.total() + poke() }}
    readonly func plus(n: Int) -> Int {{ return self.total() + n }}
    func number() {{ self.r = 9 }}
    func write() {{
        self.r = 9
        self.xs[0] = 70
    }}
    func grow() {{ for i in range(40) {{ self.xs.push(i) }} }}
}}
object Dot impl Shape {{
    var k: Int
    init(k: Int) {{ self.k = k }}
    readonly func total() -> Int {{ return self.k }}
    readonly func slow() -> Int {{ return self.k }}
    readonly func plus(n: Int) -> Int {{ return self.k }}
    func number() {{ self.k = 1 }}
    func write() {{ self.k = 1 }}
    func grow() {{ self.k = 1 }}
}}
object Hold {{
    var n: Int
    var s: Shape
    init(r: Int) {{
        self.n = 1
        self.s = Circle(r)
    }}
    func number() {{ self.s.number() }}
    func write() {{ self.s.write() }}
    func grow() {{ self.s.grow() }}
    func repl() {{ self.s = Circle(8) }}
    func at() -> *Shape {{ return self.s }}
}}
var seen = 0
var gone = 0
var change = 0
{p.decl}
func poke() -> Int {{
{arms}    return 0
}}
func through(s: Shape) -> Int {{
    val n = poke()
    return s.total() + n
}}
func maybe(s: Shape?) -> Int {{
    val n = poke()
    if s != null {{ return s.total() + n }}
    return 0
}}
func two(s: Shape, n: Int) -> Int {{
    val m = poke()
    return s.total() + n + m
}}
func holder(h: Hold) -> Int {{
    val n = poke()
    return h.s.total() + n
}}
func main(args: [String]) {{
    change = args[0].to_int().expect("change")
    val use = args[1].to_int().expect("use")
{p.setup}{p.loop.replace("@U", calls)}}}
"""


def main():
    args, pos = sys.argv[1:], []
    jobs, only, valgrind = 4, "", False
    while args:
        a = args.pop(0)
        if a == "-j":
            jobs = int(args.pop(0))
        elif a == "--only":
            only = args.pop(0)
        elif a == "--valgrind":
            valgrind = True
        else:
            pos.append(a)
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    programs = [(p, k) for p in PLACES for k in KINDS if only in "%s_%s" % (p, k)]

    def build(pk):
        name = "%s_%s" % pk
        with open(os.path.join(work, name + ".iron"), "w") as f:
            f.write(program(*pk))
        b = subprocess.run([ironc, "build", "--borrow-check=off", name + ".iron", "-o", name + ".bin"],
                           cwd=work, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=900)
        return None if b.returncode == 0 else "%s does not build:\n%s%s" % (name, b.stdout, b.stderr)

    def run(cell):
        place, kind, ci, (change, text, want), ui, use = cell
        cmd = (["valgrind", "-q", "--error-exitcode=77", "--leak-check=full"] if valgrind else []) + [
            os.path.join(work, "%s_%s.bin" % (place, kind)), str(ci), str(ui)]
        r = subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=900)
        got = ("right" if r.returncode == 0 and r.stdout == "B 3032\n" else
               next((m for m in ("changed", "pinned", "ended") if MESSAGES[m] in r.stderr), "wrong")
               if r.returncode and r.stdout == "" else "wrong")
        if valgrind and (r.returncode == 77 or "Invalid " in r.stderr or "uninitialised" in r.stderr):
            got = "invalid"
        return None if got == want else "%s %s, %s under %s: want %s, got %s (exit %d)\n    %s%s" % (
            place, kind, change, use, want, got, r.returncode, r.stdout, r.stderr[:300])

    with ThreadPoolExecutor(max_workers=jobs) as pool:
        bad = [b for b in pool.map(build, programs) if b]
        broken = {b.split(" ")[0] for b in bad}
        cells = [(p, k, ci, c, ui, u) for p, k in programs if "%s_%s" % (p, k) not in broken
                 for ci, c in enumerate(changes(p)) for ui, u in enumerate(PLACES[p].uses)]
        bad += [b for b in pool.map(run, cells) if b]
    for b in bad[:60]:
        print("FAIL", b)
    print("%d programs, %d runs, %d failed" % (len(programs), len(cells), len(bad)))
    if not bad:
        print("lent_places OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
