#!/usr/bin/env python3
"""The matrix of #2906: a write through a writable view that a function returned.

A function that is given a list may return a writable view of a list in an
element (`p[0].kids.view_mut()`). A write through that view one field into an
element frees what a view of that field reads, and where the elements of a
returned view lie is not known: only that it is under what the function was
given. tests/integration/view_part_matrix.py is the other half (#2547): what a
view that is taken through a returned view holds.

What is read and what is written (WHAT): the view `b` of a part of
`X[0].kids[0]`, and a write through `m`, the returned view of `X[0].kids`:
    text      the bytes of a String field; the field is given another String
    append    the same; `+=` on the field
    nums      a view of a list field; the field is given another list
    elem      the bytes of a String field; the element is given another value
    ret       the bytes of a String field, as a function given `X[0].kids`
              returns them; the field is given another String
    for       a `for` loop over a list field that is given another list (the
              unchecked build stops at the pin: an error of the checked modes)

Where the list lies (CONTAINERS): a global list, an array of fixed size, a field
of a global, `self`, a `var` parameter, and `caller`: `b` is of the global and
the view of a `var` parameter the caller gives the global for. And how the writable view is reached (ROUTES):
    plain     no function: `X[0].kids.view_mut()`, what the others are held to
    fn        a function returns it            val       it is bound to a `val`
    slice     it is sliced                     skip      a second function returns it on
    method    a method returns it              lambda    a lambda bound to a `val` returns it on

Who writes (WRITERS):
    callee    a function that is given the view, and holds `b`
    handed    the same, through a function it hands the view to
    methodw   the same, through a method
    lambda    a lambda bound to a `val` that is given the view
    taker     a function that is given the list, takes the view and hands it on
    direct    the function that took the view

Every cell is one program written twice: the write under the list `b` is of
(`break`) and under another list (`near`). `text` and `nums` have two near
misses more (`ret` the second): `field`, where `b` is of another field of the outer element, and
`other`, where it is of a field of the same name in a list of elements of
another type. A break is E0377 in the three modes, or E0370 where one function
takes both views (`for`: E0377 in the checked modes; the unchecked build stops
the program), and a near miss is accepted. A break that is E0377, built without
the rule, reads freed memory under valgrind, and a near miss runs clean.

`--part K/N` checks every Nth cell from the Kth on, to split a run.

Usage: view_part_write_matrix.py IRONC [--full] [--only SUBSTRING] [--part K/N]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

DECLS = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Kid {
    var label: String
    var nums: [Int]
    init(i: Int) {
        self.label = name(i)
        self.nums = [i, 2, 3]
    }
}
object Toy {
    var label: String
    var nums: [Int]
    init(i: Int) {
        self.label = name(i)
        self.nums = [i, 2, 3]
    }
}
object Row {
    var kids: [Kid]
    var toys: [Toy]
    var title: String
    var marks: [Int]
    init(i: Int) {
        self.kids = [Kid(i)]
        self.toys = [Toy(i)]
        self.title = name(i)
        self.marks = [i, 2, 3]
    }
}
func text_of(p: [Kid]) -> Bytes { return p[0].label.bytes() }
func toy_text(p: [Toy]) -> Bytes { return p[0].label.bytes() }
"""

# What one function takes through a returned view: a second view (`k`), or the
# view that is held, so there are steps nobody knows in the middle of the place
# (Fact.gap in view_check.c). A break is E0370 and a near miss is accepted by a
# unchecked build, and runs clean. (The checker takes the write to end `m`: #2851.)
CHAIN_DECLS = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Kid {
    var label: String
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.n = i
    }
}
interface Animal { readonly func legs() -> Int }
object Dog impl Animal {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func legs() -> Int { return 4 }
}
object Pup impl Animal {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func legs() -> Int { return 3 }
}
nocopy object Key {
    var tag: String
    init(i: Int) { self.tag = name(i) }
}
object Row {
    var kids: [Kid]
    var title: String
    var pets: [Animal]
    var keys: [Key]
    init(i: Int) {
        self.kids = [Kid(i)]
        self.title = name(i)
        self.pets = [Dog(1), Pup(2)]
        self.keys = [Key(1)]
    }
}
object Top {
    var rows: [Row]
    var tag: String
    init() {
        self.rows = [Row(1)]
        self.tag = name(4)
    }
}
func rows_mut(var p: [Top]) -> ViewMut[Row] { return p[0].rows.view_mut() }
func kids_mut(var p: [Row]) -> ViewMut[Kid] { return p[0].kids.view_mut() }
func main() {
    var l = [Top()]
    var o = [Top()]
    var l2 = [Row(5)]
    var m = rows_mut(l)
"""
CHAINS = {
    "break_k": ["var k = m[0].kids.view_mut()", "val b = l[0].rows[0].kids[0].label.bytes()", "k[0].label = name(7)"],
    "break_kslice": ["var k = m[0].kids.view_mut().slice(0, 1)", "val b = l[0].rows[0].kids[0].label.bytes()", "k[0].label = name(7)"],
    "break_mirror": ["val b = m[0].kids[0].label.bytes()", "l[0].rows[0].kids[0].label = name(7)"],
    "break_mirror_title": ["val b = m[0].title.bytes()", "l[0].rows[0].title = name(7)"],
    "break_mirror_rows": ["val b = m[0].title.bytes()", "l[0].rows = [Row(4)]"],
    "break_both": ["val b = m[0].kids[0].label.bytes()", "m[0].kids[0].label = name(7)"],
    "break_two": ["val b = m[0].kids[0].label.bytes()", "var q = rows_mut(l)", "q[0].kids[0].label = name(7)"],
    "break_kidsvia": ["val b = m[0].kids[0].label.bytes()", "m[0].kids = [Kid(6)]"],
    "break_kk": ["var k = m[0].kids.view_mut()", "val b = k[0].label.bytes()", "k[0].label = name(7)"],
    "near_title": ["val b = m[0].title.bytes()", "m[0].kids[0].label = name(7)"],
    "near_label": ["val b = m[0].kids[0].label.bytes()", "m[0].title = name(7)"],
    "near_tag": ["val b = m[0].title.bytes()", "l[0].tag = name(7)"],
    "near_other": ["val b = m[0].title.bytes()", "o[0].rows[0].title = name(7)"],
    "near_k": ["var k = m[0].kids.view_mut()", "val b = l[0].rows[0].title.bytes()", "k[0].label = name(7)"],
    "near_ktag": ["var k = m[0].kids.view_mut()", "val b = l[0].tag.bytes()", "k[0].label = name(7)"],
    "near_kk": ["var k = m[0].kids.view_mut()", "val b = m[0].title.bytes()", "k[0].label = name(7)"],
    "near_num": ["val b = m[0].kids[0].label.bytes()", "m[0].kids[0].n = 4"],
    # A loop over a list of interface values, none of which has a list of the
    # type of the view, and one over `nocopy` objects.
    "near_pets": ["var q = kids_mut(l2)", "for a in l2[0].pets { q[0].label = name(a.legs()) }",
                  "val b = l[0].tag.bytes()"],
    "near_keys": ["var q = kids_mut(l2)", "for a in l2[0].keys { q[0].label = name(a.tag.len()) }",
                  "val b = l[0].tag.bytes()"],
}

READ = "println(\"{b[0]}\")"
WHAT = {
    "text": ("{e}.label.bytes()", "{m}[0].label = name(77)"),
    "append": ("{e}.label.bytes()", '{m}[0].label += " and more of it than there was"'),
    "nums": ("{e}.nums.view()", "{m}[0].nums = [7, 8]"),
    "elem": ("{e}.label.bytes()", "{m}[0] = Kid(77)"),
    "ret": ("text_of({l})", "{m}[0].label = name(77)"),
    "for": ("{e}.nums", "{m}[0].nums = [7, 8]"),
}
CONTAINERS = {
    "list": dict(t="[Row]", decl="var g: [Row] = [Row(1), Row(2)]\nvar o: [Row] = [Row(3), Row(4)]\n",
                 x="g", o="o"),
    "fixed": dict(t="[Row; 2]", decl="var g: [Row; 2] = [Row(1), Row(2)]\n"
                                     "var o: [Row; 2] = [Row(3), Row(4)]\n", x="g", o="o"),
    "field": dict(t="[Row]", decl="object Shelf {\n    var rows: [Row]\n    var more: [Row]\n"
                                  "    init() {\n        self.rows = [Row(1)]\n"
                                  "        self.more = [Row(2)]\n    }\n}\nvar s = Shelf()\n",
                  x="s.rows", o="s.more"),
    "self": dict(t="[Row]", decl="", x="self.rows", o="self.more"),
    "varparam": dict(t="[Row]", decl="var g: [Row] = [Row(1), Row(2)]\nvar o: [Row] = [Row(3)]\n",
                     x="l", o="l2"),
    "caller": dict(t="[Row]", decl="var g: [Row] = [Row(1), Row(2)]\nvar o: [Row] = [Row(3)]\n",
                   x="g", o="g"),
}
ROUTES = ["plain", "fn", "val", "slice", "skip", "method", "lambda"]
WRITERS = ["callee", "handed", "methodw", "taker", "lambda", "direct"]
KINDS = {"ret": ["break", "near", "other"], "text": ["break", "near", "field", "other"], "nums": ["break", "near", "field", "other"]}
VM = "ViewMut[Kid]"


def program(what, cont, route, writer, kind):
    c = CONTAINERS[cont]
    taken, write = WHAT[what]
    where = c["o"] if kind == "near" else c["x"]
    if cont == "caller":
        # and the caller gives `g` for it, or `o`
        where = "p" if writer == "taker" else "l"
    element = f"{c['x']}[0].kids[0]"
    if kind == "other":
        element = f"{c['x']}[0].toys[0]"
    if kind == "field":
        taken = {"text": "{e}.title.bytes()", "nums": "{e}.marks.view()"}[what]
        element = f"{c['x']}[0]"
    if what == "ret" and kind == "other":
        taken = "toy_text({l})"
    taken = taken.format(e=element, l=element[:-len("[0]")])
    top = DECLS + c["decl"]
    # The writable view.
    pre = ""
    ret = "return p[0].kids.view_mut()"
    if route == "plain":
        view = f"{where}[0].kids.view_mut()"
    elif route == "method":
        top += f"object Maker {{\n    var n: Int\n    init(n: Int) {{ self.n = n }}\n    func kids(var p: {c['t']}) -> {VM} {{ {ret} }}\n}}\n"
        pre = "var maker = Maker(1)\n    "
        view = f"maker.kids({where})"
    else:
        top += f"func kids_mut(var p: {c['t']}) -> {VM} {{ {ret} }}\n"
        view = f"kids_mut({where})"
    if route == "slice":
        view += ".slice(0, 1)"
    if route == "skip":
        top += f"func skipm(q: {VM}) -> {VM} {{ return q.slice(0, 1) }}\n"
        view = f"skipm({view})"
    if route == "lambda":
        pre = f"val pass = func(q: {VM}) -> {VM} {{ return q.slice(0, 1) }}\n    "
        view = f"pass({view})"
    if route == "val":
        pre += f"val v = {view}\n    "
        view = "v"
    # The write.
    write = write.format(m="m")
    if writer == "handed":
        top += f"func wr(m: {VM}) {{ {write} }}\n"
        write = "wr(m)"
    elif writer == "methodw":
        top += f"object Writer {{\n    val n: Int\n    func wr(m: {VM}) {{ {write} }}\n}}\n"
        write = "Writer(1).wr(m)"
    elif writer == "taker":
        top += f"func wr(m: {VM}) {{ {write} }}\n"
        top += f"func take(var p: {c['t']}) {{\n    {pre}wr({view})\n}}\n"
        write = "take(l)"
    if what == "for":
        steps = f"for b in {taken} {{\n        {write}\n        println(\"{{b}}\")\n    }}"
    else:
        steps = f"val b = {taken}\n    {write}\n    {READ}"
    holder = ""
    if writer == "taker":
        body = steps
    elif writer == "direct":
        body = f"{pre}val m = {view}\n    {steps}"
    elif writer == "lambda":
        body = f"{pre}val uses = func(m: {VM}) {{\n    {steps}\n    }}\n    uses({view})"
    else:
        holder = f"func uses(m: {VM}) {{\n    {steps}\n}}\n"
        body = f"{pre}uses({view})"
    if cont == "self":
        return (top + "object Shelf {\n    var rows: [Row]\n    var more: [Row]\n    init() {\n"
                "        self.rows = [Row(1)]\n        self.more = [Row(2)]\n    }\n"
                f"    func hold() {{\n    {body}\n    }}\n}}\nvar s = Shelf()\n"
                "func main() { s.hold() }\n")
    if cont == "varparam":
        return (top + holder + f"func hold(var l: [Row], var l2: [Row]) {{\n    {body}\n}}\n"
                "func main() { hold(g, o) }\n")
    if cont == "caller":
        return (top + holder + f"func hold(var l: [Row]) {{\n    {body}\n}}\n"
                f"func main() {{ hold({'o' if kind == 'near' else 'g'}) }}\n")
    return top + holder + f"func main() {{\n    {body}\n}}\n"


def is_cell(cont, route, writer):
    """Is the cell a program the language has?"""
    if writer == "taker":
        return cont == "caller"
    if cont in ("self", "varparam"):
        return writer == "direct"   # E0370: the call is given the list and a view of it
    if writer == "lambda":
        return cont == "fixed"      # E0328, E0271: a bound lambda may not name the list
    return True


def all_cells():
    for what in WHAT:
        for cont in CONTAINERS:
            for route in ROUTES:
                for writer in WRITERS:
                    if not is_cell(cont, route, writer):
                        continue
                    for kind in KINDS.get(what, ["break", "near"]):
                        # A view that came out of a call is ended by a write
                        # through itself, whatever is written (#2851), so
                        # only a view the code names has a near miss where the
                        # function that has the view writes.
                        if (kind == "break" or route == "plain" or
                                writer not in ("lambda", "direct")):
                            yield (what, cont, route, writer, kind)


def checked(cell):
    what, cont, route, writer, kind = cell
    if what in ("text", "for"):
        return route in ("plain", "fn", "skip") or cont == "list"
    return route == "fn" and cont in ("list", "fixed", "caller") or (cont, writer) == ("list", "callee") or (
        what == "ret" and route == "fn" and writer in ("callee", "direct"))


def is_run(cell):
    what, cont, route, writer, kind = cell
    return (what != "for" and cont in ("list", "fixed", "varparam", "caller") and
            route in ("fn", "skip") and writer not in ("methodw", "direct"))


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def expected(cell, mode):
    what, cont, route, writer, kind = cell
    if kind != "break":
        return "accept"
    # The view a function takes itself is E0370's, on every build.
    if writer == "direct" and what != "for" and cont != "caller":
        return "E0370"
    # The unchecked build stops such a loop at the pin of the list; it says
    # E0377 only for what else the function holds.
    if what == "for" and '--borrow-check=off' in mode:
        return "any" if writer in ("lambda", "direct") else "accept"
    return "E0377"


def observe(ironc, work, cell, runs):
    """A failure of the cell, or None."""
    name = "_".join(cell)
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(program(*cell))
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        got = "accept" if rc == 0 else \
            "+".join(sorted(set(re.findall(r"error\[(E\d+)\]", out)))) or f"rc={rc}"
        if expected(cell, mode) not in (got, "any"):
            return f"{name}: {got}, expected {expected(cell, mode)} ({' '.join(mode) or 'default'})"
    if not runs:
        return None
    rc, out = run([ironc, "build", "--no-borrow-check", path, "-o", name + ".bin"], work)
    if rc != 0:
        return f"{name}: does not build without the rule:\n{out[:2000]}"
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, name + ".bin")],
                  work)
    fails = bool(re.search(r"Invalid (read|write)", out)) or rc != 0
    if cell[-1] == "break" and not fails:
        return f"{name}: rejected, and runs clean without the rule"
    if cell[-1] != "break" and fails:
        return f"{name}: a near miss that is wrong at run time\n{out[:2000]}"
    return None


def observe_chain(ironc, work, name, runs):
    path = os.path.join(work, f"chain_{name}.iron")
    with open(path, "w") as f:
        f.write(CHAIN_DECLS + "".join(f"    {line}\n" for line in CHAINS[name]) + f"    {READ}\n}}\n")
    rc, out = run([ironc, "check", "--borrow-check=off", path], work)
    found = sorted(set(re.findall(r"error\[(E\d+)\]", out)))
    if found != (["E0370"] if name.startswith("break") else []):
        return f"chain {name}: {found or 'accepted'}\n{out[:1500]}"
    if name.startswith("break") or not runs:
        return None
    rc, out = run([ironc, "build", "--borrow-check=off", path, "-o", f"chain_{name}.bin"], work)
    if rc != 0:
        return f"chain {name}: does not build\n{out[:1500]}"
    rc, out = run(["valgrind", "-q", "--error-exitcode=77",
                   os.path.join(work, f"chain_{name}.bin")], work)
    return f"chain {name}: a near miss that is wrong at run time\n{out[:1500]}" if rc != 0 else None


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    full = "--full" in sys.argv
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    cells = [c for c in all_cells() if (full or checked(c)) and only in "_".join(c)]
    if "--part" in sys.argv:
        k, n = (int(x) for x in sys.argv[sys.argv.index("--part") + 1].split("/"))
        cells = cells[k - 1::n]
    valgrind = shutil.which("valgrind") is not None
    with tempfile.TemporaryDirectory() as work:
        with concurrent.futures.ThreadPoolExecutor(max_workers=2 if "--part" in sys.argv else 4) as pool:
            results = list(pool.map(
                lambda c: observe(ironc, work, c, valgrind and is_run(c)), cells))
            if not only and "--part" not in sys.argv:
                results += list(pool.map(
                    lambda n: observe_chain(ironc, work, n, valgrind), CHAINS))
    failures = [r for r in results if r]
    for f in failures:
        print("FAIL: " + f)
    if failures:
        print(f"{len(failures)} of {len(cells)} cells fail")
        return 1
    broken = sum(1 for c in cells if c[-1] == "break")
    ran = sum(1 for c in cells if valgrind and is_run(c))
    print(f"view_part_write_matrix OK ({len(cells)} cells: {broken} breaks, "
          f"{len(cells) - broken} near misses; {ran} run under valgrind; {len(CHAINS)} chains)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
