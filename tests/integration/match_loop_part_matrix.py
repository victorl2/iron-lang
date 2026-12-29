#!/usr/bin/env python3
"""The matrix of #2653: a part of a `for` variable that lies in a list of the
element, read in place while other code replaces it.

The variable of a `for` loop is the bytes of the element. A loop over a view,
an array of fixed size or a bounded vector has no element to name for it, and
the match on a part of such a variable took no hold. A part behind a growable
list of the element (`x.items[0]`) lies in the buffer of that list, at one
address whoever names it, so its place is held like that of any other
subject: a change through a shared handle waits for the arm.

    PAYLOADS  what the enum carries: a `nocopy` object with a `drop` block, a
              list, an interface value, a String, an object that is copied
    PARTS     where the subject lies: `x.items[0]`, `x.items.get(0)`, a field
              of an element of a list of objects, an element of a list of lists
    CHANGES   `part` gives the subject another value; `elem` replaces the
              object it is a field of; `inner` replaces the list, `clear` and
              `push` empty it and grow it, `whole` replaces the element of the
              loop
    LOOPS     over a view parameter, a slice of one, an array, a bounded
              vector, and over the list by name, which is the twin the others
              are held to
    USES      `arm`: a match on the part; `call`: the part given by value to a
              function that makes the change and then matches on it

Every program is accepted by `ironc check --borrow-check=off`. Under valgrind none
reads or writes freed memory and none leaks, and each ends as its twin does:
with the same output, or stopped with the same message. One difference is
allowed: a loop over an array or a bounded vector pins the lists its elements
own (#2136), so a change that frees or moves such a list may stop it where the
loop over the list runs. An arm whose subject is given another value where it
lies (`part`, and `elem` for a field) also has to run to its end and print the
payload it matched.

The test runs the programs of KEPT_PAYLOADS with those changes, every third
of the other payloads with them, and every ninth of the other changes; --full
runs them all.

Usage: match_loop_part_matrix.py IRONC [--full] [--only SUBSTRING] [--jobs N]
"""
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'
RES = """nocopy object Res {
    var label: String
    init(i: Int) { self.label = name(i) }
    drop { println("drop {self.label}") }
}
"""
OBJ = """object Res {
    var label: String
    init(i: Int) { self.label = name(i) }
}
"""
SHAPES = """interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func label() -> String { return self.tag }
}
object Dot impl Shape {
    val n: Int
    readonly func label() -> String { return "dot" }
}
"""
# declarations, type of the payload, the value made of `i`, the read of `r`
PAYLOADS = {
    "nocopy": (RES, "Res", "Res({})", "r.label.upper()"),
    "list": ("", "[String]", "[name({})]", "r[0].upper()"),
    "iface": (SHAPES, "Shape", "Circle({})", "r.label().upper()"),
    "string": ("", "String", "name({})", "r.upper()"),
    "object": (OBJ, "Res", "Res({})", "r.label.upper()"),
}
# field of the element, its value, the subject, the list, an element to push
PARTS = {
    "index": ("items: [Item]", "[Item.One({})]", "items[0]", "items", "Item.Empty"),
    "get": ("items: [Item]", "[Item.One({})]", "items.get(0)", "items", "Item.Empty"),
    "field": ("cells: [Cell]", "[Cell(i)]", "cells[0].item", "cells", "Cell(k)"),
    "rows": ("rows: [[Item]]", "[[Item.One({})]]", "rows[0][0]", "rows", "[Item.Empty]"),
}
CHANGES = ("part", "elem", "inner", "clear", "push", "whole")
# type of the list, parameter of run, what it loops over, argument
LOOPS = {
    "list": ("[Nest]", "", "store.xs", ""),
    "view": ("[Nest]", "v: View[Nest], ", "v", "store.xs.view(), "),
    "slice": ("[Nest]", "v: View[Nest], ", "v.slice(0, 2)", "store.xs.view(), "),
    "array": ("[Nest; 2]", "", "store.xs", ""),
    "bounded": ("[Nest; <=3]", "", "store.xs", ""),
}
USES = ("arm", "call")
# payloads the arm reads where the subject keeps them; the others are counted
KEPT_PAYLOADS = ("nocopy", "list", "iface")
PIN = "iron: list changed while a pointer to one of its elements is in use"
READ = "read NAME NUMBER {} LONG ENOUGH FOR THE HEAP"


def program(payload, part, change, loop, use):
    decls, ptype, make, read = PAYLOADS[payload]
    field, value, subject, lst, pushed = PARTS[part]
    ltype, param, source, arg = LOOPS[loop]
    new = make.format("i + 10")
    at = f"store.xs[i].{lst}"
    changed = {
        "part": f"store.xs[i].{subject.replace('.get(0)', '[0]')} = Item.One({new})",
        "elem": f"{at}[0] = Cell(i + 10)" if part == "field" else f"{at}[0] = [Item.One({new})]",
        "inner": f"{at} = []",
        "clear": f"{at}.clear()",
        "push": f"for k in range(9) {{ {at}.push({pushed}) }}",
        "whole": "store.xs[i] = Nest(i + 10)",
    }[change]

    def arm(place, pad):
        return (f"{pad}match {place} {{\n{pad}    Item.One(r) -> {{\n{pad}        change(store, i)\n"
                f'{pad}        println("read {{{read}}}")\n{pad}    }}\n'
                f'{pad}    Item.Empty -> {{ println("empty") }}\n{pad}}}\n')
    called = f"func use(it: Item, store: shared Store, i: Int) {{\n{arm('it', '    ')}}}\n"
    body = arm(f"x.{subject}", "        ") if use == "arm" else f"        use(x.{subject}, store, i)\n"
    return (NAME + decls + f"enum Item {{ Empty, One({ptype}) }}\n"
            + f"object Cell {{\n    var item: Item\n    init(i: Int) {{ self.item = Item.One({make.format('i')}) }}\n}}\n"
            + f"object Nest {{\n    var {field}\n    init(i: Int) {{ self.{lst} = {value.format(make.format('i'))} }}\n}}\n"
            + f"object Store {{\n    var xs: {ltype}\n    init() {{ self.xs = [Nest(0), Nest(1)] }}\n}}\n"
            + f"func change(store: shared Store, i: Int) {{ {changed} }}\n"
            + (called if use == "call" else "")
            + f"func run({param}store: shared Store) {{\n    var i = 0\n    for x in {source} {{\n{body}"
            + "        i = i + 1\n    }\n}\n"
            + f"func main() {{\n    val store = shared Store()\n    run({arg}store)\n    println(\"end\")\n}}\n")


def cells():
    for payload in PAYLOADS:
        for part in PARTS:
            for change in CHANGES:
                if change == "elem" and part not in ("field", "rows"):
                    continue
                for use in USES:
                    yield payload, part, change, use


def in_place(cell):
    """The change gives the subject another value and leaves its lists alone."""
    return cell[2] == "part" or cell[1:3] == ("field", "elem")


def run(ironc, work, cell, loop):
    """(error or None, how it ended, its output)"""
    name = "_".join(cell + (loop,))
    where = os.path.join(work, name)
    os.makedirs(where)
    with open(os.path.join(where, "p.iron"), "w") as f:
        f.write(program(*cell[:3], loop, cell[3]))
    try:
        for command in (["check"], ["build", "-o", "p"]):
            r = subprocess.run([ironc, command[0], "--borrow-check=off", "p.iron"] + command[1:], cwd=where,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
            if r.returncode != 0:
                return f"{command[0]} fails:\n" + r.stdout.decode("utf-8", "replace"), "", ""
        r = subprocess.run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                            "--errors-for-leak-kinds=definite", "--log-file=vg", "./p"], cwd=where,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600,
                           preexec_fn=no_core)
        with open(os.path.join(where, "vg"), errors="replace") as f:
            log = f.read()
        out = r.stdout.decode("utf-8", "replace")
        err = r.stderr.decode("utf-8", "replace")
        if "Invalid " in log or "uninitialised" in log or r.returncode == 77:
            return f"memory error or leak:\n{log[:1500]}", "", out
        if r.returncode == 0:
            return None, "ran", out
        stop = next((line for line in err.splitlines() if line.startswith("iron: ")), None)
        if stop is None:
            return f"exit {r.returncode}:\n{err[:1500]}", "", out
        return None, stop, out
    finally:
        shutil.rmtree(where, ignore_errors=True)


def no_core():
    import resource
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def main():
    args = sys.argv[1:]
    ironc = os.path.abspath(args[0])
    full = "--full" in args
    only = args[args.index("--only") + 1] if "--only" in args else ""
    jobs = int(args[args.index("--jobs") + 1]) if "--jobs" in args else 4
    if shutil.which("valgrind") is None:
        print("match_loop_part_matrix SKIPPED (no valgrind)")
        return 0
    others = [loop for loop in LOOPS if loop != "list"]
    todo = {}
    count = 0
    for cell in cells():
        for loop in others:
            count += 1
            every = 9 if not in_place(cell) else 1 if cell[0] in KEPT_PAYLOADS else 3
            if full or count % every == 0:
                if only in "_".join(cell + (loop,)):
                    todo.setdefault(cell, []).append(loop)
    failures = []
    programs = ran = stopped = 0
    work = tempfile.mkdtemp(prefix="match_loop_part")
    try:
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            started = {(cell, loop): pool.submit(run, ironc, work, cell, loop)
                       for cell, loops in todo.items() for loop in ["list"] + loops}
            done = {key: f.result() for key, f in started.items()}
        for (cell, loop), (error, end, out) in done.items():
            programs += 1
            name = "_".join(cell + (loop,))
            twin = done[(cell, "list")]
            if error:
                failures.append(f"{name}: {error}")
                continue
            if end == "ran":
                ran += 1
            else:
                stopped += 1
            pinned = loop in ("array", "bounded") and end == PIN and not in_place(cell)
            if twin[0] is None and (end, out) != twin[1:] and not pinned:
                failures.append(f"{name}: ends otherwise than the loop over the list:\n"
                                f"  {end}\n{out}\n  {twin[1]}\n{twin[2]}")
            if in_place(cell) and cell[3] == "arm" and \
                    (end != "ran" or [line for line in out.splitlines() if line.startswith("read ")]
                     != [READ.format(0), READ.format(1)]):
                failures.append(f"{name}: does not read what it matched:\n  {end}\n{out}")
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for text in failures[:20]:
        print("FAIL:", text)
    if failures or not programs:
        print(f"match_loop_part_matrix FAILED ({len(failures)} failures in {programs} programs)")
        return 1
    print(f"match_loop_part_matrix OK ({programs} programs under valgrind: {ran} ran to their end, "
          f"{stopped} stopped, none read freed memory)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
