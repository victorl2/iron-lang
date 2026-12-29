#!/usr/bin/env python3
"""A bounded vector that gets shorter ends a view of it, whatever its elements
are (#3167).

`pop()`, `remove()`, `clear()` and an assignment leave a view longer than the
vector. Nothing is freed when the elements are numbers, so the view read
elements the vector no longer has. Each cell is

  source   where the vector is kept, and what the view is of
  change   what is done to it
  route    `named`: a function that is called makes the change (E0377 on every
           build)
           `loop`: a function that is given the view loops over it and makes
           the change in the round (E0377 on every build)
           `value`: a function value makes it, which no rule follows: the
           program stops before the view is read again
           `task`: a task makes it, whose handle is kept in a list
           `written`: the program is written out below

and what the change does to the view:

  ENDS     the view has an element the vector does not have
  RULE     it may have: a refusal where the change has a name (a vector is
           assigned, an element of it is removed), and at run time the program
           goes on, since the vector is long enough
  STAYS    accepted, and the view reads what the vector has

A program that runs prints what the vector holds at that moment. No cell makes
an invalid read or write.

Usage: matrix.py IRONC [--jobs N] [--only TEXT] [--part K/N] [--release]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ENDS, RULE, STAYS = "ends", "rule", "stays"
STOP = "value changed while a view of it is in use"

HEAD = '''object Pt {
    val x: Int
    val y: Int
}
object Few { val xs: [Int; <=3] }
object Pair { val two: [Int; 2] }
object Named {
    val name: String
    val xs: [Int; <=3]
}
object Open {
    var xs: [Int; <=3]
    init(xs: [Int; <=3]) { self.xs = xs }
}
object Deep {
    val maybe: [Int; <=3]?
    val both: (Int, [Int; <=3])
    val few: [Few; 2]
}
enum Slot { Full([Int; <=3]), Empty }
interface Shown { func show(f: func() -> Void) }
object Card impl Shown {
    val xs: [Int; <=3]
    func show(f: func() -> Void) {
        val v = self.xs.view()
        println(text(v))
        f()
        println(text(v))
    }
}
object Blank impl Shown {
    val n: Int
    func show(f: func() -> Void) { f() }
}
func text(v: View[Int]) -> String {
    var out = ""
    for x in v { out = "{out}{x} " }
    return out
}
func deep(n: Int) -> Deep {
    var xs: [Int; <=3] = []
    for i in range(n) { xs.push(i + 1) }
    return Deep(xs, (n, xs), [Few(xs), Few(xs)])
}
func put(var to: Few, xs: [Int; <=3]) { to = Few(xs) }
func run(f: func() -> Void) { f() }
func put_later(var to: Few) { run(func() { to = Few([9]) }) }
func cell(l: shared Open) -> Open { return Open(l.xs) }
'''

INTS = "var g: [Int; <=4] = [1, 2, 3]"
FEW = "var g: [Few] = [Few([1, 2, 3]), Few([4])]"
COLUMNS = "var held: [Few, layout: soa] = [Few([5])]\n"
ROWS = "var g: [[Int; <=3]; <=3] = [[1], [2, 3]]"

# name: (globals, the view (a View[Int]), what it reads first,
#        {change: (statements, what it does, what the view reads then)})
SOURCES = {
    "ints": (INTS, "g.view()", "1 2 3 ", {
        "pop": ("val p = g.pop()", ENDS, None),
        "remove": ("val p = g.remove(0)", ENDS, None),
        "clear": ("g.clear()", ENDS, None),
        "assign_short": ("g = [9]", ENDS, None),
        "assign_none": ("g = []", ENDS, None),
        "assign_same": ("g = [7, 8, 9]", RULE, "7 8 9 "),
        "assign_long": ("g = [6, 7, 8, 9]", RULE, "6 7 8 "),
        "pop_push": ("val p = g.pop(); g.push(77)", ENDS, None),
        "push": ("g.push(4)", STAYS, "1 2 3 "),
        "insert": ("g.insert(0, 9)", STAYS, "9 1 2 "),
        "reverse": ("g.reverse()", STAYS, "3 2 1 "),
        "sort": ("g[0] = 5; g.sort()", STAYS, "2 3 5 "),
        "element": ("g[1] = 5", STAYS, "1 5 3 "),
        "read": ("println(\"{g.len()}\")", STAYS, "1 2 3 "),
    }),
    # (The rule does not tell elements apart; the stop does.)
    "ints_first": (INTS, "g.view().slice(0, 1)", "1 ", {
        "pop": ("val p = g.pop()", RULE, "1 "),
        "remove_last": ("val p = g.remove(2)", RULE, "1 "),
        "remove": ("val p = g.remove(0)", ENDS, None),
        "assign_one": ("g = [9]", RULE, "9 "),
        "clear": ("g.clear()", ENDS, None),
    }),
    "ints_last": (INTS, "g.view().slice(2, 3)", "3 ", {
        "pop": ("val p = g.pop()", ENDS, None),
        "assign_short": ("g = [8, 9]", ENDS, None),
    }),
    "field": ("var g: Open = Open([1, 2, 3])", "g.xs.view()", "1 2 3 ", {
        "pop": ("val p = g.xs.pop()", ENDS, None),
        "assign": ("g.xs = [9]", ENDS, None),
        "around": ("g = Open([9])", ENDS, None),
        "around_same": ("g = Open([7, 8, 9])", RULE, "7 8 9 "),
        "push": ("g.xs.clear(); g.xs.push(1)", ENDS, None),
    }),
    # Beside a String the value that is written owns memory.
    "beside_text": ("var g: Named = Named(\"a\", [1, 2, 3])", "g.xs.view()", "1 2 3 ", {
        "around": ("g = Named(\"b\", [9])", ENDS, None),
        "around_same": ("g = Named(\"b\", [7, 8, 9])", RULE, "7 8 9 "),
    }),
    "in_list": (FEW, "g[0].xs.view()", "1 2 3 ", {
        "assign": ("g[0] = Few([9])", ENDS, None),
        "assign_same": ("g[0] = Few([7, 8, 9])", RULE, "7 8 9 "),
        "set": ("g.set(0, Few([9]))", ENDS, None),
        "reverse": ("g.reverse()", ENDS, None),
        "other_row": ("g[1] = Few([])", RULE, "1 2 3 "),
        "remove": ("val p = g.remove(0)", ENDS, None),
    }),
    "in_list_same": ("var g: [Few] = [Few([1, 2]), Few([3, 4])]", "g[0].xs.view()", "1 2 ", {
        "reverse": ("g.reverse()", RULE, "3 4 ")}),
    "in_columns": ("var g: [Few, layout: soa] = [Few([1, 2, 3]), Few([4])]", "g[0].xs.view()", "1 2 3 ", {
        "assign": ("g[0] = Few([9])", ENDS, None),
        "assign_same": ("g[0] = Few([7, 8, 9])", RULE, "7 8 9 "),
        "reverse": ("g.reverse()", ENDS, None),
        "set": ("g.set(0, Few([9]))", ENDS, None),
        "var": ("put(g[0], [9])", ENDS, None),
        "var_same": ("put(g[0], [7, 8, 9])", RULE, "7 8 9 "),
        "captured": ("put_later(g[0])", ENDS, None),
    }),
    # A place outside the columns, in a program that keeps objects of its type
    # in columns: a `var` parameter is assigned by one function for both.
    "beside_columns": (COLUMNS + "var g: Few = Few([1, 2, 3])", "g.xs.view()", "1 2 3 ", {
        "assign": ("g = Few([9])", ENDS, None),
        "var": ("put(g, [9])", ENDS, None),
        "var_same": ("put(g, [7, 8, 9])", RULE, "7 8 9 "),
        "captured": ("put_later(g)", ENDS, None),
    }),
    "rows_beside_columns": (COLUMNS + FEW, "g[0].xs.view()", "1 2 3 ", {
        "assign": ("g[0] = Few([9])", ENDS, None),
        "var": ("put(g[0], [9])", ENDS, None),
        "var_same": ("put(g[0], [7, 8, 9])", RULE, "7 8 9 "),
    }),
    "rows": ("var g: [[Int; <=3]] = [[1, 2], [3]]", "g[0].view()", "1 2 ", {
        "assign": ("g[0] = [9]", ENDS, None),
        "pop": ("val p = g[0].pop()", ENDS, None),
        "reverse": ("g.reverse()", ENDS, None),
        "element": ("g[0][1] = 5", STAYS, "1 5 "),
    }),
    "nested": (ROWS, "g[1].view()", "2 3 ", {
        "pop": ("val p = g.pop()", ENDS, None),
        "pop_inner": ("val p = g[1].pop()", ENDS, None),
        "remove": ("val p = g.remove(0)", ENDS, None),
        "insert": ("g.insert(0, [4])", ENDS, None),
        "insert_same": ("g.insert(1, [4, 5])", RULE, "4 5 "),
        "reverse": ("g.reverse()", ENDS, None),
        "assign": ("g[1] = [9]", ENDS, None),
        "around": ("g = [[1]]", ENDS, None),
        "around_same": ("g = [[1], [8, 9]]", RULE, "8 9 "),
        "push": ("g.push([4])", STAYS, "2 3 "),
        "element": ("g[1][0] = 5", STAYS, "5 3 "),
    }),
    "in_fixed": ("var g: [[Int; <=3]; 2] = [[1], [2, 3]]", "g[1].view()", "2 3 ", {
        "assign": ("g[1] = [9]", ENDS, None),
        "around": ("g = [[1], [2]]", ENDS, None),
        "around_same": ("g = [[1], [8, 9]]", RULE, "8 9 "),
        "reverse": ("g.reverse()", ENDS, None),
    }),
    # An array of fixed size has all its elements while it is there itself.
    "fixed_inside": ("var g: [Pair; <=3] = [Pair([1, 2]), Pair([3, 4])]", "g[1].two.view()", "3 4 ", {
        "pop": ("val p = g.pop()", ENDS, None),
        "around": ("g = [Pair([8, 9])]", ENDS, None),
        "around_same": ("g = [Pair([6, 7]), Pair([8, 9])]", RULE, "8 9 "),
        "assign": ("g[1] = Pair([8, 9])", STAYS, "8 9 "),
        "reverse": ("g.reverse()", STAYS, "1 2 "),
    }),
    "fixed": ("var g: [Int; 3] = [1, 2, 3]", "g.view()", "1 2 3 ", {
        "assign": ("g = [7, 8, 9]", STAYS, "7 8 9 ")}),
    "few_in_deep": ("var g: Deep = deep(3)", "g.few[1].xs.view()", "1 2 3 ", {
        "around": ("g = deep(1)", ENDS, None), "around_same": ("g = deep(3)", RULE, "1 2 3 ")}),
    "other": (INTS + "\nvar h: [Int; <=4] = [1, 2]", "g.view()", "1 2 3 ", {
        "pop": ("val p = h.pop()", STAYS, "1 2 3 "), "assign": ("h = []", STAYS, "1 2 3 ")}),
}
ROUTES = ("named", "loop", "value", "task")

# Written out: the vector behind a handle, in an interface value, in a payload,
# of other elements, given on as a `var` parameter or through a pointer.
MAIN = "func main() {\n    val hs: [func(func() -> Void) -> Void] = [hold]\n    hs[0](change)\n}\n"
WRITTEN = {
    "receiver/assign": ('''var g: [Shown] = [Card([1, 2, 3]), Blank(1)]
func change() { g[0] = Card([9]) }
func hold(f: func() -> Void) { g[0].show(f) }
''' + MAIN, "1 2 3 ", ENDS, None),
    "receiver/bounded": ('''var g: [Shown; <=2] = [Card([1, 2, 3])]
func change() { g[0] = Card([9]) }
func hold(f: func() -> Void) { g[0].show(f) }
''' + MAIN, "1 2 3 ", "panics", None),
    "receiver/self": ('''object Box2 {
    var xs: [Int; <=4]
    init() { self.xs = [1, 2, 3] }
    func cut() { val p = self.xs.pop() }
    func each(f: func() -> Void) {
        val v = self.xs.view()
        println(text(v))
        f()
        println(text(v))
    }
}
var g: Box2 = Box2()
func main() { g.each(func() { g.cut() }) }
''', "1 2 3 ", "E0377", None),
    "handle/cut": ('''func change(l: shared Open) { val p = l.xs.pop() }
func read(v: View[Int], l: shared Open, f: func(shared Open) -> Void) {
    println(text(v))
    f(l)
    println(text(v))
}
func main() {
    val l = shared Open([1, 2, 3])
    val fs: [func(shared Open) -> Void] = [change]
    read(l.xs.view(), l, fs[0])
}
''', "1 2 3 ", ENDS, None),
    "handle/named": ('''func change(l: shared Open) { l.xs = [9] }
func read(v: View[Int], l: shared Open) {
    println(text(v))
    change(l)
    println(text(v))
}
func main() {
    val l = shared Open([1, 2, 3])
    read(l.xs.view(), l)
}
''', "1 2 3 ", "E0377", None),
    "var/named": ('''func cut(var xs: [Int; <=4]) { val p = xs.pop() }
var g: [Int; <=4] = [1, 2, 3]
func change() { cut(g) }
func main() {
    val v = g.view()
    println(text(v))
    change()
    println(text(v))
}
''', "1 2 3 ", "E0377", None),
    "var/value": ('''func cut(var xs: [Int; <=4]) { xs = [9] }
var g: [Int; <=4] = [1, 2, 3]
func change() { cut(g) }
func hold(f: func() -> Void) {
    val v = g.view()
    println(text(v))
    f()
    println(text(v))
}
''' + MAIN, "1 2 3 ", ENDS, None),
    "view_mut/value": ('''var g: [[Int; <=3]] = [[1, 2], [3]]
func change() {
    val m = g.view_mut()
    m[0] = [9]
}
func hold(f: func() -> Void) {
    val v = g[0].view()
    println(text(v))
    f()
    println(text(v))
}
''' + MAIN, "1 2 ", ENDS, None),
    "bytes/value": ('''var g: [UInt8; <=4] = [65, 66, 67]
func change() { val p = g.pop() }
func hold(f: func() -> Void) {
    val v = g.view()
    println(v.to_string())
    f()
    println(v.to_string())
}
''' + MAIN, "ABC", ENDS, None),
    "objects/value": ('''var g: [Pt; <=4] = [Pt(1, 2), Pt(3, 4)]
func change() { g = [Pt(5, 6)] }
func hold(f: func() -> Void) {
    val v = g.view()
    println("{v[1].x}")
    f()
    println("{v[1].x}")
}
''' + MAIN, "3", ENDS, None),
    "objects/named": ('''var g: [Pt; <=4] = [Pt(1, 2), Pt(3, 4)]
func change() { val p = g.pop() }
func main() {
    val v = g.view()
    println("{v[1].x}")
    change()
    println("{v[1].x}")
}
''', "3", "E0377", None),
    # The call returns a view of something under what it is given.
    "part/named": ('''func first(rows: View[[Int; <=3]]) -> View[Int] { return rows[0].view() }
var g: [[Int; <=3]; <=3] = [[1, 2], [3]]
func change() { g[0] = [9] }
func main() {
    val v = first(g.view())
    println(text(v))
    change()
    println(text(v))
}
''', "1 2 ", "E0377", None),
    "part/value": ('''func first(rows: View[[Int; <=3]]) -> View[Int] { return rows[0].view() }
var g: [[Int; <=3]; <=3] = [[1, 2], [3]]
func change() { g[0] = [9] }
func hold(f: func() -> Void) {
    val v = first(g.view())
    println(text(v))
    f()
    println(text(v))
}
''' + MAIN, "1 2 ", ENDS, None),
    # The view of the whole list goes on with the row that is assigned.
    "whole/value": ('''var g: [[Int; <=3]] = [[1, 2], [3]]
func change() { g[0] = [9] }
func hold(f: func() -> Void) {
    val v = g.view()
    println(text(v[0].view()))
    f()
    println(text(v[0].view()))
}
''' + MAIN, "1 2 ", STAYS, "9 "),
    "lambda/value": ('''func hold(f: func() -> Void) { f() }
func main() {
    var g: [Int; <=4] = [1, 2, 3]
    val v = g.view()
    println(text(v))
    val change = func() { val p = g.pop() }
    hold(change)
    println(text(v))
}
''', "1 2 3 ", "refused", None),
    "read_before": ('''var g: [Int; <=4] = [1, 2, 3]
func change() { g = [9] }
func hold(f: func() -> Void) {
    val v = g.view()
    println(text(v))
    f()
    println(text(g.view()))
}
''' + MAIN, "1 2 3 ", STAYS, "9 "),
    # A loop over the vector itself, and an element that is lent, are as before.
    "loop_itself": ('''var g: [Int; <=4] = [1, 2, 3]
func change() { g = [9] }
func main() {
    var seen = ""
    for x in g {
        change()
        seen = "{seen}{x} "
    }
    println(seen)
    println("{g.len()}")
}
''', "1 2 3 ", STAYS, "1"),
    "payload/value": ('''var g: Slot = Slot.Full([1, 2, 3])
func change() { g = Slot.Full([9]) }
func hold(f: func() -> Void) {
    match g {
        Slot.Full(xs) -> {
            val v = xs.view()
            println(text(v))
            f()
            println(text(v))
        }
        Slot.Empty -> {}
    }
}
''' + MAIN, "1 2 3 ", "any", "1 2 3 "),
}


def cells():
    for source, (decl, make, first, changes) in SOURCES.items():
        for change, (body, does, then) in changes.items():
            for route in ROUTES:
                yield f"{source}/{change}/{route}", program(decl, make, body, route), first, does, then, route
    for name, (text, first, does, then) in WRITTEN.items():
        yield "written/" + name, HEAD + text, first, does, then, "written"


def program(decl, make, body, route):
    text = HEAD + decl + "\nfunc change() {\n    " + "\n    ".join(body.split("; ")) + "\n}\n"
    read = "println(text(v))"
    if route == "named":
        return text + f"func main() {{\n    val v = {make}\n    {read}\n    change()\n    {read}\n}}\n"
    if route == "loop":
        return text + f'''func each(v: View[Int]) {{
    {read}
    var out = ""
    var first = true
    for i in range(2) {{
        if i == 1 {{ change() }}
        for x in v {{ if i == 1 {{ out = "{{out}}{{x}} " }} }}
    }}
    println(out)
}}
func main() {{ each({make}) }}
'''
    if route == "value":
        return text + f"func hold(f: func() -> Void) {{\n    val v = {make}\n    {read}\n    f()\n    {read}\n}}\n" + MAIN
    # The channel orders the change after the view is taken; the handle is
    # awaited out of a list, which ties it to no `spawn` for the check.
    return text + f'''val go = Channel[Int](1)
func start() -> Task[Int] {{
    val t = spawn("a") {{
        val n = go.recv()
        change()
        return 1
    }}
    return t.take()
}}
func main() {{
    var hs: [Task[Int]] = []
    hs.push(start())
    val v = {make}
    {read}
    go.send(1)
    val r = await hs.pop()
    {read}
}}
'''


def run_cell(ironc, flags, work, cell):
    key, text, first, does, then, route = cell
    path = os.path.join(work, key.replace("/", "_") + ".iron")
    with open(path, "w") as f:
        f.write(text)
    env = dict(os.environ, IRON_OFFLINE="1")
    binary = path[:-5] + ".bin"
    p = subprocess.run([ironc, "build", "--borrow-check=off", *flags, path, "-o", binary], cwd=work, env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    text = p.stdout.decode(errors="replace")
    codes = set(re.findall(r"error\[(E\d+)\]", text))
    refused = does in ("E0377", "refused") or (route in ("named", "loop") and does in (ENDS, RULE))
    if refused:
        good = codes == {"E0377"} or (does == "refused" and codes == {"E0370"})
        return key, None if good else f"expected E0377, got {sorted(codes)}\n{text}"
    if p.returncode:
        return key, "does not build:\n" + text
    p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", binary], cwd=work,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    os.unlink(binary)
    err, out = p.stderr.decode(errors="replace"), p.stdout.decode(errors="replace").splitlines()
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return key, "a memory error:\n" + err
    stopped = p.returncode != 0 and out == [first]
    if does == ENDS and not (stopped and STOP in err):
        return key, f"did not stop (exit {p.returncode}), printed {out}\n{err}"
    if does == "panics" and not (stopped and "iron: " in err):
        return key, f"did not stop (exit {p.returncode}), printed {out}\n{err}"
    ran = p.returncode == 0 and out and [out[0], out[-1]] == [first, then]
    if does in (RULE, STAYS) and not ran:
        return key, f"exit {p.returncode}, printed {out}, expected {first!r} and {then!r}\n{err}"
    if does == "any" and not (ran or (stopped and STOP in err)):
        return key, f"exit {p.returncode}, printed {out}\n{err}"
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {"--jobs": "4", "--only": "", "--part": "0/1"}
    flags, rest = [], argv[2:]
    while rest:
        a = rest.pop(0)
        if a in opt:
            opt[a] = rest.pop(0)
        elif a == "--release":
            flags = ["--release"]
        else:
            sys.exit("unknown argument: " + a)
    if subprocess.run(["sh", "-c", "command -v valgrind"], stdout=subprocess.DEVNULL).returncode:
        print("bounded_shorter SKIPPED (no valgrind)")
        return 0
    k, n = (int(x) for x in opt["--part"].split("/"))
    todo = [c for c in cells() if opt["--only"] in c[0]][k::n]
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt["--jobs"])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, flags, work, c), todo):
            if why:
                bad += 1
                print(f"FAIL {key}: {why}")
    print(f"bounded_shorter: {len(todo)} programs, {bad} failed")
    return 1 if bad or not todo else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
