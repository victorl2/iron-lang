#!/usr/bin/env python3
"""The matrix of #3852: does the thread rule see what a function or a method
a task calls reads through a `shared` handle in the value it is given, when
a function beside the task writes the object?

HOLDERS, how the value holds the handle: in a field, two fields down, in a
list, an optional, an enum, a tuple, a map, behind a pointer, a weak handle,
another `shared` handle, an interface value, a generic object.
READERS, how the callee comes to it: by itself, with a helper that is given
the handle, through a local, in a closure, in a callee it gives the value
to, in what a callee gives back, as a function given by name, and as a
method where the holder is an object.
By the kind of the object (a list, a map, a set, an object), and written by
the name of the global or under another name.

    race    the function runs while the task may: E0379 in the checked modes
    after   it runs after the `await`: accepted
    away    the callee has the value and reads nothing through the handle,
            or reads another handle of it: accepted
    alone   the programs of ALONE

Usage: callee_reads_matrix.py IRONC [--keep DIR] [--race]

`--race` builds one program for each holder and reader without the checker
and with the thread sanitizer, and says which it saw race: not a part of the
test.
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

MODES = ("off", "on", "strict")
# kind: (type, a new one, a read through H, a write through H)
KINDS = {"L": ("[Int]", "shared [3, 1]", "H.len()", "H.push(i)"),
         "M": ("Map[Int, Int]", "shared Map[Int, Int]()", "H.len()", "H.put(i, i)"),
         "S": ("Set[Int]", "shared Set[Int]()", "H.len()", "H.add(i)"),
         "O": ("Cell", "shared Cell()", "H.n", "H.n = i")}
HEAD = """object Cell {
    var n: Int
    init() { self.n = 0 }
}
object Tally {
    var k: Int
    init() { self.k = 0 }
}
object Holds {
    val h: shared T
    val t: shared Tally
    val tag: Int
METHODS}
object Outer { val v: Holds }
object Points { val p: *Holds }
object Weak { val w: weak T }
object Any2[U] { val u: U }
interface Read { readonly func ask() -> Int }
object Asked impl Read {
    val h: shared T
    readonly func ask() -> Int { return READ_SELF }
}
enum Has { Some(shared T), None }
func look(h: shared T) -> Int { return READ_H }
func away(h: Holds) -> Int { return h.tag }
func tally(h: Holds) -> Int { return h.t.k }
func keeps(h: Holds) -> shared Holds { return shared Holds(h.h, h.t, 2) }
"""
METHOD = """    readonly func m_self() -> Int { return READ_SELF }
    readonly func m_helper() -> Int { return look(self.h) }
    readonly func m_local() -> Int {
        val h = self.h
        return READ_H
    }
    readonly func m_closure() -> Int {
        val f = func() -> Int { return READ_SELF }
        return f()
    }
    readonly func m_method() -> Int { return self.m_self() }
    readonly func m_function() -> Int { return f_field_self(self) }
"""
IF = "if h != null { return %s }\n    return 0"
# holder: (type, the value that holds G, statements that end with `h` read)
HOLDERS = {
    "field":     ("Holds", "Holds(G, shared Tally(), 1)", "val h = X.h\n    return %s"),
    "nested":    ("Outer", "Outer(Holds(G, shared Tally(), 1))", "return LOOK(X.v.h)"),
    "list":      ("[shared T]", "[G]", "return LOOK(X[0])"),
    "walked":    ("[shared T]", "[G]", "for h in X { return %s }\n    return 0"),
    "optional":  ("shared T?", "G", "val h = X\n    " + IF),
    "in_option": ("Holds?", "Holds(G, shared Tally(), 1)", "val o = X\n    if o != null { return LOOK(o.h) }\n    return 0"),
    "payload":   ("Has", "Has.Some(G)", "match X {\n        Has.Some(h) -> { return %s }\n        Has.None -> { return 0 }\n    }"),
    "tuple":     ("(shared T, Int)", "(G, 1)", "val (h, k) = X\n    return %s"),
    "map":       ("Map[Int, shared T]", None, "return LOOK(X.get(0))"),
    "pointer":   ("Points", None, "return LOOK(X.p.h)"),
    "weak":      ("Weak", "Weak(G.weak())", "val h = X.w.shared()\n    " + IF),
    "behind":    ("shared Holds", "shared Holds(G, shared Tally(), 1)", "return LOOK(X.h)"),
    "interface": ("Read", "Asked(G)", "return X.ask()"),
    "generic":   ("Any2[shared T]", "Any2[shared T](G)", "return LOOK(X.u)"),
}
BEFORE = {"map": "var v = Map[Int, shared T]()\n    v.put(0, G)",
          "pointer": "var held = Holds(G, shared Tally(), 1)\n    val v = Points(held)"}
# An interface value is not copied into a local, and neither it nor a list or
# a map is captured by a closure that is stored.
NOT_FOR = {("interface", "local"), ("interface", "kept"), ("interface", "closure"), ("list", "closure"), ("walked", "closure"), ("map", "closure")}
COPIED = ("list", "walked", "map")
READERS = ("self", "helper", "local", "closure", "given", "kept", "named")
METHODS = ("self", "helper", "local", "closure", "method", "function")

LINKS = """object Cell {
    var n: Int
    init() { self.n = 0 }
}
object Link {
    val c: shared Cell
    val next: shared Link?
    readonly func sum() -> Int {
        var s = self.c.n
        val m = self.next
        if m != null { s += m.sum() }
        return s
    }
    readonly func walk() -> Int {
        var s = 0
        var m = self.next
        while m != null {
            s += m.c.n
            m = m.next
        }
        return s
    }
}
val G = shared Cell()
func change() { for i in range(4) { G.n = i } }
"""
MAIN = """func main() {
    %s
    val t = spawn("t") {
        var s = 0
        for i in range(4) { s += %s }
        return s
    }
    change()  -- CELL c
    println("{await t >= 0}")
}
"""
ELEMENTS = LINKS + "func look(c: shared Cell) -> Int { return c.n }\nfunc one(c: shared Cell) -> Int { return 1 }\n"
GLOBALS = """object Cell {
    var n: Int
    init() { self.n = 0 }
}
object Lim { val max: Int }
object Pair {
    val c: shared Cell
    val l: shared Lim
    readonly func cell() -> shared Cell { return self.c }
    readonly func lim() -> shared Lim { return self.l }
}
val G = shared Cell()
func change() { for i in range(4) { G.n = i } }
"""
RENAMED = GLOBALS.replace("{ for i in range(4) { G.n = i } }", "{\n    val z = G\n    for i in range(4) { z.n = i }\n}")
RUN = "func run(f: func() -> shared Cell) -> shared Cell { return f() }\n"
SECOND = GLOBALS + """interface Has {
    readonly func cell() -> shared Cell
}
object Kept impl Has {
    val l: shared Lim
    val c: shared Cell
    readonly func cell() -> shared Cell { return self.c }
}
func rd(xs: [Has]) -> Int { return xs[0].cell().n }
func none(xs: [Has]) -> Int { return xs.len() }
"""
PAIR = MAIN.replace("%s", "val v = Pair(G, shared Lim(3))", 1)
ALONE = {
    "chain_method": (True, LINKS + MAIN % ("val v = Link(shared Cell(), shared Link(G, null))", "v.sum()")),
    "chain_loop":   (True, LINKS + MAIN % ("val v = Link(shared Cell(), shared Link(G, null))", "v.walk()")),
    "map_named":    (True, ELEMENTS + MAIN % ("val v = [G]", "v.map(look)[0]")),
    "map_inside":   (True, ELEMENTS + "func firsts(xs: [shared Cell]) -> Int { return xs.map(look)[0] }\n"
                     + MAIN % ("val v = [G]", "firsts(v)")),
    "map_unread":   (False, ELEMENTS + MAIN % ("val v = [G]", "v.map(one)[0]")),
    "each_inside":  (True, ELEMENTS + "func total(xs: [shared Cell]) -> Int {\n    var s = 0\n"
                     "    xs.forEach(func(c: shared Cell) { s += c.n })\n    return s\n}\n"
                     + MAIN % ("val v = [G]", "total(v)")),
    "in_a_field":   (True, ELEMENTS + "object Runs {\n    val c: shared Cell\n    val f: threadsafe func(shared Cell) -> Int\n"
                     "    readonly func go() -> Int { return self.f(self.c) }\n}\n"
                     + MAIN % ("val v = Runs(G, look)", "v.go()")),
    "with_a_text":  (True, """object Name {
    var s: String
    init(s: String) { self.s = s }
}
object View2 {
    val c: shared Name
    readonly func ok() -> Int {
        if self.c.s.len() > 2 { return 1 }
        return 0
    }
}
val G = shared Name("a name")
func change() { for i in range(4) { G.s = "a value long enough for the heap {i}" } }
""" + MAIN % ("val v = View2(G)", "v.ok()")),
    # A function reads through a handle that a global holds, or that is the
    # object of another global.
    "global_field":   (True, GLOBALS + "val B = Pair(G, shared Lim(3))\nfunc rd() -> Int { return B.c.n }\n" + MAIN % ("val v = 1", "rd()")),
    "global_list":    (True, GLOBALS + "val B = [G]\nfunc rd() -> Int {\n    val c = B[0]\n    return c.n\n}\n" + MAIN % ("val v = 1", "rd()")),
    "global_given":   (True, GLOBALS + "val B = Pair(G, shared Lim(3))\nfunc inner(p: Pair) -> Int { return p.c.n }\nfunc rd() -> Int { return inner(B) }\n"
                       + MAIN % ("val v = 1", "rd()")),
    "global_alias":   (True, GLOBALS + "val B = G\nfunc rd() -> Int { return B.n }\n" + MAIN % ("val v = 1", "rd()")),
    "global_unread":  (False, GLOBALS + "val B = Pair(G, shared Lim(3))\nfunc rd() -> Int { return B.l.max }\n" + MAIN % ("val v = 1", "rd()")),
    "global_other":   (False, RENAMED
                       + "val B = shared Cell()\nfunc rd() -> Int { return B.n }\n" + MAIN % ("val v = 1", "rd()")),
    # The way to the handle is lost, the object it is of is not.
    "getter":         (False, GLOBALS + "func rd(p: Pair) -> Int { return p.lim().max }\n" + PAIR % "rd(v)"),
    "getter_race":    (True, GLOBALS + "func rd(p: Pair) -> Int { return p.cell().n }\n" + PAIR % "rd(v)"),
    "handed_back":    (False, GLOBALS + "func same(p: Pair) -> Pair { return p }\nfunc rd(p: Pair) -> Int { return same(p).l.max }\n" + PAIR % "rd(v)"),
    "in_a_tuple":     (False, GLOBALS + "func rd(p: Pair) -> Int {\n    val y = (p, 1)\n    val (a, b) = y\n    return a.l.max\n}\n" + PAIR % "rd(v)"),
    "in_a_tuple_race": (True, GLOBALS + "func rd(p: Pair) -> Int {\n    val y = (p, 1)\n    val (a, b) = y\n    return a.c.n\n}\n" + PAIR % "rd(v)"),
    "mapped_part":    (False, GLOBALS + "func top(p: Pair) -> Int { return p.l.max }\n" + MAIN % ("val v = [Pair(G, shared Lim(3))]", "v.map(top)[0]")),
    # An interface whose every method is in view, and one step past those kept.
    "far":            (True, GLOBALS + "object A1 { val p: Pair }\nobject A2 { val a: A1 }\nobject A3 { val a: A2 }\nobject A4 { val a: A3 }\n"
                       "func rd(x: A4) -> Int { return x.a.a.a.p.c.n }\n" + MAIN % ("val v = A4(A3(A2(A1(Pair(G, shared Lim(3))))))", "rd(v)")),
    "far_unread":     (False, GLOBALS + "object A1 { val p: Pair }\nobject A2 { val a: A1 }\nobject A3 { val a: A2 }\nobject A4 { val a: A3 }\n"
                       "func rd(x: A4) -> Int { return x.a.a.a.p.l.max }\n" + MAIN % ("val v = A4(A3(A2(A1(Pair(G, shared Lim(3))))))", "rd(v)")),
    # A function gives back a handle out of a global: which one is not said.
    "global_getter":  (True, RENAMED + "val B = shared Pair(G, shared Lim(1))\nfunc cell() -> shared Cell { return B.c }\n"
                       "func rd() -> Int { return cell().n }\n" + MAIN % ("val v = 1", "rd()")),
    "global_getter_unread": (False, RENAMED + "val B = shared Pair(G, shared Lim(1))\nfunc lim() -> shared Lim { return B.l }\n"
                       "func rd() -> Int { return lim().max }\n" + MAIN % ("val v = 1", "rd()")),
    "global_crossed": (True, RENAMED + "object Crossed {\n    val c: shared Lim\n    val d: shared Cell\n}\n"
                       "val B = Crossed(shared Lim(1), G)\nfunc make() -> Pair { return Pair(B.d, B.c) }\n"
                       "func rd() -> Int { return make().c.n }\n" + MAIN % ("val v = 1", "rd()")),
    # The handle is not in the first field of what implements the interface.
    "second_field":   (True, SECOND + MAIN % ("val v: [Has] = [Kept(shared Lim(1), G)]", "rd(v)")),
    "second_field_unread": (False, SECOND + MAIN % ("val v: [Has] = [Kept(shared Lim(1), G)]", "none(v)")),
    # The handle comes out of a function value.
    "lambda_gives":   (True, GLOBALS + RUN + "func rd(p: Pair) -> Int {\n    val q = p.c\n"
                       "    return run(func() -> shared Cell { return q }).n\n}\n" + PAIR % "rd(v)"),
    "lambda_mapped":  (True, GLOBALS + "func rd(p: Pair) -> Int {\n    val q = p.c\n"
                       "    return [0].map(func(i: Int) -> shared Cell { return q })[0].n\n}\n" + PAIR % "rd(v)"),
    "lambda_other":   (False, GLOBALS + "func rd(p: Pair) -> Int {\n    val q = p.l\n"
                       "    return [0].map(func(i: Int) -> shared Lim { return q })[0].max\n}\n" + PAIR % "rd(v)"),
    "function_gives": (True, RENAMED + RUN + "func give() -> shared Cell { return G }\n"
                       "func rd() -> Int { return run(give).n }\n" + MAIN % ("val v = 1", "rd()")),
    "global_function": (True, RENAMED + "func give() -> shared Cell { return G }\n"
                       "val F: threadsafe func() -> shared Cell = give\nfunc rd() -> Int { return F().n }\n"
                       + MAIN % ("val v = 1", "rd()")),
    # Ten handles of another object, and one that is not read.
    "many_ways":      (False, GLOBALS + "object Many {\n    val c: shared Cell\n"
                       + "".join(f"    val l{i}: shared Lim\n" for i in range(10)) + "}\nfunc rd(m: Many) -> Int { return "
                       + " + ".join(f"m.l{i}.max" for i in range(10)) + " }\n"
                       + MAIN % ("val v = Many(G" + ", shared Lim(1)" * 10 + ")", "rd(v)")),
    # Only the global has a handle to its object.
    "made_here":    (False, ELEMENTS + MAIN % ("val v = Link(shared Cell(), null)", "v.sum()")),
    "size_only":    (False, ELEMENTS + "func size[U](xs: [U]) -> Int { return xs.len() }\n"
                     + MAIN % ("val v = [G]", "size(v)")),
}


def fill(text, kind, handle="h"):
    type_, _, read, _ = KINDS[kind]
    text = text.replace("READ_SELF", read.replace("H", "self.h")).replace("READ_H", read.replace("H", "h"))
    text = re.sub(r"\bT\b", type_, text)
    return text.replace("%s", read.replace("H", handle))


def readers_of(holder, kind):
    """The callees over one holder: their declarations and names."""
    type_, _, body = HOLDERS[holder]
    out, names = "", []
    for r in READERS:
        if (holder, r) in NOT_FOR:
            continue
        name = f"f_{holder}_{r}"
        here = body.replace("X", "x")
        copy = ".copy()" if holder in COPIED else ""
        if r == "self":
            text = here
        elif r == "helper":
            text = here.replace("%s", "look(h)")
        elif r == "local":
            text = f"val y = x{copy}\n    " + body.replace("X", "y")
        elif r == "closure":
            text = "val f = func() -> Int {\n    " + here + "\n    }\n    return f()"
        elif r == "given":
            text = f"return f_{holder}_self(x)"
        elif r == "kept":
            out += f"func k_{holder}(x: {type_}) -> {type_} {{ return x{copy} }}\n"
            text = f"return f_{holder}_self(k_{holder}(x))"
        else:
            out += (f"func r_{holder}(x: {type_}, f: func({type_}) -> Int) -> Int {{ return f(x) }}\n")
            text = f"return r_{holder}(x, f_{holder}_self)"
        out += f"func {name}(x: {type_}) -> Int {{\n    {text.replace('LOOK', 'look')}\n}}\n"
        names.append((r, name + "(v)"))
    if holder == "field":
        names += [("m_" + m, f"v.m_{m}()") for m in METHODS]
    if holder == "behind":
        names += [("m_" + m, f"v.m_{m}()") for m in METHODS[:3]]
    return out, names


def program(kind, how, holder, when, loops=4, only=None):
    out = HEAD.replace("METHODS", METHOD)
    decls, names = readers_of(holder, kind)
    out += decls if holder == "field" else readers_of("field", kind)[0] + decls
    if when == "away":
        names = [("away", "away(v)"), ("tally", "tally(v)"), ("keeps", "keeps(v).tag")]
    out = fill(out, kind)
    _, new, _, write = KINDS[kind]
    made = HOLDERS[holder][1]
    before = fill(BEFORE.get(holder) or f"val v: {HOLDERS[holder][0]} = {made}", kind)
    cells = []
    for name, call in names:
        if only and name != only:
            continue
        cells.append(name)
        if how == "direct":
            change = f"for i in range({loops}) {{ {write.replace('H', 'g_' + name)} }}"
        else:
            change = f"val z = g_{name}\n    for i in range({loops}) {{ {write.replace('H', 'z')} }}"
        late = when == "after"
        out += (f"val g_{name} = {new}\nfunc change_{name}() {{\n    {change}\n}}\nfunc cell_{name}() {{\n"
                f"    {re.sub(r'G(?=[,.)]|]|$)', 'g_' + name, before, flags=re.M)}\n"
                f"    val t = spawn(\"t\") {{\n        var s = 0\n        for i in range({loops}) {{ s += {call} }}\n"
                f"        return s\n    }}\n"
                + ("" if late else f"    change_{name}()  -- CELL {name}\n")
                + "    println(\"{await t >= 0}\")\n"
                + (f"    change_{name}()  -- CELL {name}\n" if late else "") + "}\n")
    return out + "func main() {\n" + "".join(f"    cell_{c}()\n" for c in cells) + "}\n"


def run(args, env=None):
    p = subprocess.run(args, capture_output=True, text=True, timeout=240, env={**os.environ, **(env or {})})
    return p.returncode, p.stdout + p.stderr


def refused(ironc, path, mode):
    _, out = run([ironc, "check", "--borrow-check=" + mode, path])
    found = {}
    for code, line in re.findall(r"error\[(E\d+)\][^\n]*\n\s+--> [^\n]*?:(\d+):\d+", out):
        found.setdefault(int(line), set()).add(code)
    return found, out


def check(ironc, work, job):
    kind, how, holder, when = job
    text = ALONE[holder][1] if when == "alone" else program(kind, how, holder, when)
    races = ALONE[holder][0] if when == "alone" else when == "race"
    path = os.path.join(work, "_".join(job) + ".iron")
    with open(path, "w") as f:
        f.write(text)
    lines = {m.group(1): i for i, t in enumerate(text.split("\n"), 1) if (m := re.search(r"-- CELL (\w+)", t))}
    wrong = []
    for mode in MODES:
        found, out = refused(ironc, path, mode)
        want = {"E0379"} if races and mode != "off" else set()
        for name, line in lines.items():
            got = found.pop(line, set())
            if got != want:
                wrong.append(f"{'_'.join(job)} {mode}: `{name}` got {sorted(got) or 'no error'}")
        if found:
            wrong.append(f"{'_'.join(job)} {mode}: other errors {found}\n{out[:1500]}")
    return wrong, len(lines) * len(MODES)


def race(ironc, work):
    env = {"IRON_CFLAGS": "-fsanitize=thread -g -O0"}

    def one(job):
        holder, reader = job
        path = os.path.join(work, f"race_{holder}_{reader}.iron")
        with open(path, "w") as f:
            f.write(program("O", "direct", holder, "race", 300000, reader))
        code, out = run([ironc, "build", "--borrow-check=off", path, "-o", path[:-5] + ".bin"], env)
        if code:
            return job, "not built"
        for _ in range(4):
            code, out = run([path[:-5] + ".bin"], {"TSAN_OPTIONS": "halt_on_error=1"})
            if "data race" in out:
                break
        os.remove(path[:-5] + ".bin")
        return job, "race" if "data race" in out else f"exit {code}" if code else "nothing seen"

    count = {}
    jobs = [(h, r) for h in HOLDERS for r, _ in readers_of(h, "O")[1]]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for job, what in pool.map(one, jobs):
            count[what] = count.get(what, 0) + 1
            if what != "race":
                print(" ".join(job), what)
    print(count)
    return 0


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    jobs = [(k, how, h, when) for k in KINDS for how in ("direct", "renamed") for h in HOLDERS
            for when in ("race", "after", "away") if (when != "away" or h == "field")
            # A weak handle to a list does not exist (E0300).
            and (h, k) != ("weak", "L")]
    jobs += [("O", "direct", name, "alone") for name in ALONE]
    failures, verdicts = [], 0
    with tempfile.TemporaryDirectory() as work:
        if "--keep" in sys.argv:
            work = os.path.abspath(sys.argv[sys.argv.index("--keep") + 1])
            os.makedirs(work, exist_ok=True)
        if "--race" in sys.argv:
            return race(ironc, work)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for wrong, count in pool.map(lambda j: check(ironc, work, j), jobs):
                failures += wrong
                verdicts += count
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    print(f"callee_reads_matrix OK ({verdicts} verdicts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
