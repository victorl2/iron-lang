#!/usr/bin/env python3
"""The matrix of #3706: does the thread rule see that a task reads what a
`shared` handle shares, when a function beside the task writes it?

Columns, the read: every method that only reads, of a list, a map and a set
(METHODS of borrow_builtins.c, through the table of
receiver_writes_matrix.py), a `readonly` method, a field, an element and a
`for`.
Rows, the way the task has the handle: WAYS below, each of them the object
of a global. The function writes the object by the name of the global, or
under another one.

    race    the function runs while the task may: E0379 in the checked modes
            (E0380 where the task calls a function that reads the global)
    after   the function runs after the `await`: accepted
    fresh   the task reads an object made by the function that starts it,
            not that of the global: accepted
    other   the task reads a table of another type, made by a call:
            accepted
    alone   the programs of ALONE: which object a new one is not

Usage: shared_reads_matrix.py IRONC REPOSITORY [--keep DIR] [--race]

`--race` builds one program for each cell of `race` without the checker and
with the thread sanitizer, and says which it saw race: not a part of the
test.
"""
import concurrent.futures
import os
import re
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import receiver_writes_matrix as methods  # noqa: E402

TYPES = {"L": ("[Int]", "[3, 1, 2]"), "M": ("Map[Int, Int]", "Map[Int, Int]()"),
         "S": ("Set[Int]", "Set[Int]()"), "O": ("Counter", "Counter()")}
CHANGE = {"L": "R.push(i)", "M": "R.put(i, i)", "S": "R.add(i)", "O": "R.hit()"}
# Reads that are no method of METHODS.
EXTRA = {"L": {"index": "val q = R[0]", "loop": "for q in R { s += 1 }"},
         "S": {"loop": "for q in R { s += 1 }"},
         "O": {"field": "val q = R.n", "field_len": "val q = R.xs.len()"}, "M": {}}
# `get(1)` of a map stops the program when the key is not there; a view of
# what a handle shares is E0370.
LEFT_OUT = {("L", "view"), ("O", "idle"), ("O", "hit"), ("O", "touch")}

# way: (before the task, the handle in the task, around the read)
WAYS = {
    "local":    ("val a = G", "a", "%s"),
    "second":   ("val z = G\n    val a = z", "a", "%s"),
    "in_task":  ("val z = G", "a", "val a = z\n            %s"),
    "field":    ("val a = Holds_K(G)", "a.h", "%s"),
    "behind":   ("val a = shared Holds_K(G)", "a.h", "%s"),
    "element":  ("val a = [G]", "a[0]", "%s"),
    "optional": ("val a: shared T? = G", "a", "if a != null {\n            %s\n            }"),
    "weak":     ("val w = G.weak()", "a", "val a = w.shared()\n            if a != null {\n            %s\n            }"),
    "payload":  ("val e = Has_K.Some(G)", "a",
                 "match e {\n            Has_K.Some(a) -> {\n            %s\n            }\n            Has_K.None -> {}\n            }"),
    "part":     ("val (a, n) = (G, 1)", "a", "%s"),
    "result":   ("val a = pick_C()", "a", "%s"),
    "call":     ("", "pick_C()", "%s"),
    "call_field": ("", "row_C().h", "%s"),
    "in_map":   ("val a = shared Map[Int, shared T]()\n    a.put(1, G)", "a.get(1)", "%s"),
}
# A weak handle to a list does not exist (E0300).
NOT_FOR = {("weak", "L")}


SLOT = """object Slot {
    var c: shared Node?
    init() { self.c = null }
}
object Node {
    var n: Int
    val p: *Slot
    init(p: *Slot) {
        self.n = 0
        self.p = p
    }
}
var S = Slot()
val G = shared Node(S)
"""
READER = """    val t = spawn("t") {
        var s = 0
        for i in range(4) { s += %s }
        return s
    }
    change()  -- CELL c
    println("{await t >= 0}")
"""
# name: (does it race, the program)
ALONE = {
    # The object a local makes is reached from the global through a pointer.
    "pointer_to_a_handle": (True, SLOT + """func change() {
    val c = G.p.c
    if c != null { for i in range(4) { c.n = i } }
}
func main() {
    val z = G
    println("{z.n}")
    val a = shared Node(S)
    S.c = a
""" + READER % "a.n" + "}\n"),
    "pointer_to_a_handle_one_name": (True, SLOT + """func poke(x: shared Node) {
    val c = x.p.c
    if c != null { for i in range(4) { c.n = i } }
}
func change() { poke(G) }
func main() {
    val a = shared Node(S)
    S.c = a
""" + READER % "a.n" + "}\n"),
    "pointer_in_a_table": (True, """object Slot {
    var c: shared Map[Int, *Slot]?
    init() { self.c = null }
}
var S = Slot()
val G = shared Map[Int, *Slot]()
func change() {
    val h = G
    val c = h.get(0).c
    if c != null { for i in range(4) { c.put(i, S) } }
}
func main() {
    G.put(0, S)
    val a = shared Map[Int, *Slot]()
    S.c = a
""" + READER % "a.len()" + "}\n"),
    # A pointer that leads to no handle.
    "pointer_to_a_number": (False, """object Node {
    var n: Int
    val p: *Int
    init(p: *Int) {
        self.n = 0
        self.p = p
    }
}
var S = 1
val G = shared Node(S)
func change() {
    val h = G
    for i in range(4) { h.n = i }
}
func main() {
    val a = shared Node(S)
""" + READER % "a.n" + "}\n"),
    # A `for` over the global gives its handle no other name.
    "loop_over_the_global": (False, """val G = shared Set[Int]()
func change() { for i in range(4) { G.add(i) } }
func made() -> shared Set[Int] {
    val s = shared Set[Int]()
    s.add(1)
    return s
}
func main() {
    val a = made()
""" + READER % "a.len()" + """    var n = 0
    for x in G { n += x }
    println("{n}")
}
"""),
}


def put(text, name):
    return re.sub(r"\bR\b", name, text)


def reads(kind, table):
    found = {m: c for m, c in methods.CALLS[kind].items() if not table[kind][m] and (kind, m) not in LEFT_OUT}
    return {**found, **EXTRA[kind]}


def head(kind):
    t = TYPES[kind][0]
    return (methods.HEAD + f"object Holds_{kind} {{ val h: shared {t} }}\n"
            f"enum Has_{kind} {{\n    Some(shared {t}),\n    None,\n}}\n")


def declared(kind, cell, how, loops):
    t, new = TYPES[kind]
    g = f"g_{cell}"
    body = {"direct": f"    for i in range({loops}) {{ {put(CHANGE[kind], g)} }}",
            "renamed": f"    val h = {g}\n    for i in range({loops}) {{ {put(CHANGE[kind], 'h')} }}"}[how]
    return (f"val {g} = shared {new}\nfunc change_{cell}() {{\n{body}\n}}\n"
            f"func pick_{cell}() -> shared {t} {{ return {g} }}\n"
            f"func row_{cell}() -> Holds_{kind} {{ return Holds_{kind}({g}) }}\n")


def cell_text(kind, cell, how, way, read, when, loops=4):
    t, new = TYPES[kind]
    before, handle, around = WAYS[way]
    source = f"shared {new}" if when == "fresh" else f"g_{cell}"
    fill = lambda s: re.sub(r"\bT\b", t, re.sub(r"\bG\b", source, s)).replace("_K", "_" + kind).replace("_C", "_" + cell)
    call = f"    change_{cell}()  -- CELL {cell}\n"
    return (declared(kind, cell, how, loops) + f"func cell_{cell}() {{\n    {fill(before)}\n"
            f"    val t = spawn(\"t\") {{\n        var s = 0\n        for i in range({loops}) {{\n            "
            f"{fill(around) % put(read, fill(handle))}\n        }}\n        return s\n    }}\n"
            + (call if when != "after" else "") + "    println(\"{await t >= 0}\")\n"
            + (call if when == "after" else "") + "}\n")


def program(kind, how, way, when, table):
    out, names = head(kind), []
    for m, read in reads(kind, table).items():
        out += cell_text(kind, m, how, way, read, when)
        names.append(m)
    return out + "func main() {\n" + "".join(f"    cell_{m}()\n" for m in names) + "}\n", names


def other_types(how):
    """A task reads a `Map[Int, Bool]` a call made while a `Map[Int, Int]`
    is written, and the same of two sets."""
    out = methods.HEAD
    for cell, kind, other, read in (("map", "M", "Map[Int, Bool]", "a.has(i)"),
                                    ("set", "S", "Set[String]", "a.len() > i")):
        out += declared(kind, cell, how, 4).replace(f"func row_{cell}() -> Holds_{kind} {{ return Holds_{kind}(g_{cell}) }}\n", "")
        out += (f"func make_{cell}() -> shared {other} {{ return shared {other}() }}\nfunc cell_{cell}() {{\n"
                f"    val a = make_{cell}()\n    val t = spawn(\"t\") {{\n        var s = 0\n"
                f"        for i in range(4) {{ if {read} {{ s += 1 }} }}\n        return s\n    }}\n"
                f"    change_{cell}()  -- CELL {cell}\n    println(\"{{await t}}\")\n}}\n")
    return out + "func main() {\n    cell_map()\n    cell_set()\n}\n", ["map", "set"]


def alone(ironc, work, name):
    races, text = ALONE[name]
    path = methods.write(work, "alone_" + name, text)
    wrong = []
    for mode in methods.MODES:
        found, out = methods.refused(ironc, path, mode)
        want = {methods.cells_of(text)["c"][0]: {"E0379"}} if races and mode != methods.OFF else {}
        if found != want:
            wrong.append(f"alone {name} {mode[0]}: got {found}, not {want}\n{out[:1200]}")
    return wrong, len(methods.MODES)


def check(ironc, work, job, table):
    kind, how, way, when = job
    if when == "alone":
        return alone(ironc, work, how)
    text, names = other_types(how) if when == "other" else program(kind, how, way, when, table)
    name = "_".join(job)
    path = methods.write(work, name, text)
    wrong = []
    for mode in methods.MODES:
        found, out = methods.refused(ironc, path, mode)
        want = when == "race" and mode != methods.OFF
        for m, (line, _) in methods.cells_of(text).items():
            codes = found.pop(line, set())
            if want and not codes:
                # The task calls a function that reads the global: named there.
                start = text.split("\n").index(f"func cell_{m}() {{") + 1
                for at in [n for n in found if start <= n <= line and way.startswith("call")]:
                    codes |= found.pop(at)
                codes = {"E0379"} if codes == {"E0380"} else codes
            if codes != ({"E0379"} if want else set()):
                wrong.append(f"{name} {mode[0]}: `{m}` got {sorted(codes) or 'no error'}")
        if found:
            wrong.append(f"{name} {mode[0]}: other errors {found}\n{out[:1200]}")
    return wrong, len(names) * len(methods.MODES)


def race(ironc, work, table):
    # -O0: the C compiler drops a read whose result nothing uses.
    env = {"IRON_CFLAGS": "-fsanitize=thread -g -O0"}

    def one(job):
        kind, how, way, m = job
        # A read that visits every element is long already.
        loops = 5000 if m in ("copy", "keys", "values", "map", "filter", "reduce", "forEach", "sum", "loop") else 300000
        first = f"    g_{m}.put(1, 1)\n" if kind == "M" else ""
        # An unused number is read by nothing: Iron drops it too.
        read = reads(kind, table)[m]
        if m in ("len", "count", "field", "field_len", "index", "get", "get_unchecked", "get_or", "sum"):
            read = read.replace("val q =", "s +=")
        text = (head(kind) + cell_text(kind, m, how, way, read, "race", loops)
                + f"func main() {{\n{first}    cell_{m}()\n}}\n")
        path = methods.write(work, "race_" + "_".join(job), text)
        code, out = methods.run([ironc, "build", *methods.OFF, path, "-o", path[:-5] + ".bin"], env)
        if code != 0:
            return job, "not built"
        for _ in range(4):
            code, out = methods.run([path[:-5] + ".bin"], {"TSAN_OPTIONS": "halt_on_error=1"})
            if "data race" in out:
                break
        os.remove(path[:-5] + ".bin")
        return job, "race" if "data race" in out else f"exit {code}" if code else "nothing seen"

    jobs = [(k, how, way, m) for k in TYPES for way in WAYS if (way, k) not in NOT_FOR
            for i, m in enumerate(reads(k, table)) for how in ("direct", "renamed")
            # every read by its plainest way, and every way with two reads
            if way == "local" or i < 2]
    count = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        for job, what in pool.map(one, jobs):
            count[what] = count.get(what, 0) + 1
            if what != "race":
                print(" ".join(job), what)
    print(count)
    return 0


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc, repository = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    table, failures = methods.read_table(repository)
    jobs = [(k, how, way, when) for k in TYPES for how in ("direct", "renamed") for way in WAYS
            for when in ("race", "after", "fresh")
            if (way, k) not in NOT_FOR
            # What a function hands out is the global's, and a task that
            # calls one reads a global that `change` writes by name.
            and not (when == "fresh" and way not in ("local", "second", "in_task"))
            and not (when == "after" and way.startswith("call") and how == "direct")]
    jobs += [("tables", how, "result", "other") for how in ("direct", "renamed")]
    jobs += [("tables", name, "", "alone") for name in ALONE]
    with tempfile.TemporaryDirectory() as work:
        if "--keep" in sys.argv:
            work = os.path.abspath(sys.argv[sys.argv.index("--keep") + 1])
            os.makedirs(work, exist_ok=True)
        if "--race" in sys.argv:
            return race(ironc, work, table)
        verdicts = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for wrong, count in pool.map(lambda j: check(ironc, work, j, table), jobs):
                failures += wrong
                verdicts += count
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    print(f"shared_reads_matrix OK ({verdicts} verdicts)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
