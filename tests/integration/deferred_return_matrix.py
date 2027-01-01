#!/usr/bin/env python3
"""A returned pointer and what runs between the `return` and the caller (#2340).

usage: deferred_return_matrix.py <ironc> [name part]

A `return` computes its value, then the `defer` blocks of every block it
leaves run and the locals are dropped, and only then does the caller read the
result. Rows are the ways a function returns a pointer into the value of a
place of interface type (as it is, bound first, in an object, in a tuple, as
an optional, through a getter, from a method, from a lambda, ...), columns
what runs in between.

Each cell says whether the pointer is stale for the caller. A stale one must
stop the program built with the checker off, and be rejected with E0376 in
the modes `on` and `strict`; any other program must be accepted and run to
its end. The rows of STOPPED are stopped at run time although the pointer is
good (#2125): there a stop is counted, not failed.
"""
import concurrent.futures
import os
import subprocess
import sys
import tempfile

HEADER = """
object Cell {
    val v: Int
    val marks: [Int]
}
interface Shape {
    func cell() -> *Cell
    func count() -> Int
}
object Circle impl Shape {
    val c: Cell
    func cell() -> *Cell { return self.c }
    func count() -> Int { return self.c.marks.len() }
}
object Square impl Shape {
    val pad: Int
    val k: Cell
    func cell() -> *Cell { return self.k }
    func count() -> Int { return self.k.marks.len() }
}
func mk(n: Int) -> Shape {
    if n % 2 == 0 { return Circle(Cell(n, [n, n])) }
    return Square(4096, Cell(n, [n]))
}
object Holder {
    var a: Shape
    var b: Shape
    var n: Int
    init(x: Int) {
        self.a = mk(x)
        self.b = mk(x + 1)
        self.n = x
    }
    func get() -> *Cell { return self.a.cell() }
    func turn(x: Int) { self.a = mk(x) }
    func turn_b(x: Int) { self.b = mk(x) }
    func look() -> Int { return self.a.count() }
}
func turn_of(var h: Holder) { h.a = mk(3) }
var G: Holder = Holder(2)
var seen: Int = 0
object Ref { val p: *Cell }
func run(f: func() -> *Cell) -> Int { return f().v }
func run_twice(f: func() -> *Cell) -> Int {
    val a = f().v
    return a + f().v
}
"""

# Only where they are used: a `drop` block that assigns the global may run
# wherever a value that can hold one is named.
ENDERS = {
    "Ender()": "object Ender {\n    val n: Int\n    init() { self.n = 1 }\n    drop { G.a = mk(3) }\n}\n",
    "Counter()": "object Counter {\n    val n: Int\n    init() { self.n = 1 }\n    drop { seen += 1 }\n}\n",
}

# name: (the function, with @E for what is registered before the `return` and
# @H for the holder; the setup; what the caller reads)
LOCAL = "var h = Holder(2)"
ROWS = {
    "direct": ("func f(var h: Holder) -> *Cell {\n@E    return h.a.cell()\n}", LOCAL, "f(h).v"),
    "named by the caller": ("func f(var h: Holder) -> *Cell {\n@E    return h.a.cell()\n}", LOCAL + "\n    val p = f(h)", "p.v"),
    "bound first": ("func f(var h: Holder) -> *Cell {\n@E    val q = h.a.cell()\n    return q\n}", LOCAL + "\n    val p = f(h)", "p.v"),
    "in an object": ("func f(var h: Holder) -> Ref {\n@E    return Ref(h.a.cell())\n}", LOCAL + "\n    val p = f(h)", "p.p.v"),
    "in a tuple": ("func f(var h: Holder) -> (Int, *Cell) {\n@E    return (1, h.a.cell())\n}", LOCAL + "\n    val (one, p) = f(h)", "p.v + one"),
    "optional": ("func f(var h: Holder) -> ?*Cell {\n@E    if h.n > 100 { return null }\n    return h.a.cell()\n}\n"
                 "func rd(q: ?*Cell) -> Int {\n    if q != null { return q.v }\n    return 0\n}", LOCAL + "\n    val p = f(h)", "rd(p)"),
    "one of two": ("func f(var h: Holder) -> *Cell {\n@E    if h.n > 100 { return h.b.cell() }\n    return h.a.cell()\n}", LOCAL + "\n    val p = f(h)", "p.v"),
    "getter": ("func f(var h: Holder) -> *Cell {\n@E    return h.get()\n}", LOCAL + "\n    val p = f(h)", "p.v"),
    "in a loop": ("func f(var h: Holder) -> *Cell {\n    for i in range(3) {\n@E        if i == 1 { return h.a.cell() }\n    }\n    return h.a.cell()\n}",
                  LOCAL + "\n    val p = f(h)", "p.v"),
    "of a global": ("func f() -> *Cell {\n@E    return G.a.cell()\n}", "val p = f()", "p.v"),
    "of a global, in a block": ("func f() -> *Cell {\n    if G.n > 0 {\n@E        return G.a.cell()\n    }\n    return G.b.cell()\n}", "val p = f()", "p.v"),
    "a lambda": ("", LOCAL + "\n    val f = func() -> *Cell {\n@E    return h.a.cell()\n    }\n    val p = f()", "p.v"),
    "a lambda given": ("", LOCAL + "\n    val n = run(func() -> *Cell {\n@E    return h.a.cell()\n    })", "n"),
    "a lambda run twice": ("", LOCAL + "\n    val n = run_twice(func() -> *Cell {\n@E    return h.a.cell()\n    })", "n"),
    "a lambda in a task": ("", "val t = spawn(\"t\") {\n    var h = Holder(2)\n    val f = func() -> *Cell {\n@E    return h.a.cell()\n    }\n    println(\"{f().v}\")\n    }\n    await t", "1"),
    "a lambda of a global": ("val f: func() -> *Cell = func() -> *Cell {\n@E    return G.a.cell()\n}", "val p = f()", "p.v"),
}
GLOBAL = {"of a global", "of a global, in a block", "a lambda of a global"}
METHOD = ("object Keeper {{\n    var h: Holder\n    init() {{ self.h = Holder(2) }}\n"
          "    func f() -> *Cell {{\n{0}        return self.h.a.cell()\n    }}\n}}")

# name: (what stands before the `return`, stale)
COLUMNS = {
    "nothing": ("", False),
    "assigned": ("defer { @H.a = mk(3) }", True),
    "assigned by a method": ("defer @H.turn(3)", True),
    "assigned by a function": ("defer turn_of(@H)", True),
    "the object assigned": ("defer { @H = Holder(5) }", True),
    "on some path": ("defer { if @H.n > 0 { @H.a = mk(3) } }", True),
    "the second defer": ("defer { @H.n = 5 }\n    defer { @H.a = mk(3) }\n    defer { @H.n = 6 }", True),
    "another field": ("defer { @H.b = mk(3) }", False),
    "another field by a method": ("defer @H.turn_b(3)", False),
    "only read": ("defer { @H.n += @H.look() }", False),
    "a number": ("defer { @H.n = 7 }", False),
    "a defer of an earlier block": ("if @H.n > 0 {\n        defer { @H.a = mk(4) }\n        @H.n = 5\n    }", False),
    "assigned before": ("@H.a = mk(4)", False),
}
GLOBAL_COLUMNS = {
    "a local that replaces it when it ends": ("val e = Ender()", True),
    "a local that counts when it ends": ("val e = Counter()", False),
}


def program(row, decl, setup, read, late, holder):
    late = late.replace("@H", holder)
    late = f"    {late}\n" if late else ""
    ender = "".join(text for made, text in ENDERS.items() if made in late)
    return (f"{HEADER}{ender}{decl.replace('@E', late)}\nfunc main() {{\n    {setup.replace('@E', late)}\n"
            f"    println(\"{{{read}}}\")\n}}\n")


def programs():
    for row, (decl, setup, read) in ROWS.items():
        here = row in GLOBAL
        for col, (late, stale) in (COLUMNS | GLOBAL_COLUMNS if here else COLUMNS).items():
            if row == "one of two" and col.startswith("another field"):
                continue   # the other `return` is stale, on a path that is not taken
            yield f"{row} / {col}", stale, program(row, decl, setup, read, late, "G" if here else "h")
    for col, (late, stale) in COLUMNS.items():
        late = late.replace("@H", "self.h")
        late = f"        {late}\n" if late else ""
        yield (f"a method / {col}", stale, f"{HEADER}{METHOD.format(late)}\nfunc main() {{\n    var k = Keeper()\n"
               "    val p = k.f()\n    println(\"{p.v}\")\n}\n")
    # What is returned is no pointer, or is read before the change.
    for name, kind, value in (("a number", "Int", "h.a.cell().v"), ("a length", "Int", "h.a.cell().marks.len()"),
                              ("a text", "String", "\"{h.a.cell().v}\"")):
        yield (f"{name} / assigned", False, f"{HEADER}func f(var h: Holder) -> {kind} {{\n    defer {{ h.a = mk(3) }}\n"
               f"    return {value}\n}}\nfunc main() {{\n    {LOCAL}\n    println(\"{{f(h)}}\")\n}}\n")
    # A lambda that a `defer` runs returns to the code of the `defer`.
    inner = "val n = run(func() -> *Cell { @L return h.b.cell() })\n        seen += n"
    for name, late, stale in (
            ("its result", inner.replace("@L", ""), False),
            ("its result, before the place is assigned", inner.replace("@L", "") + "\n        h.b = mk(3)", False),
            ("its own defer", inner.replace("@L", "defer { h.b = mk(3) }\n"), True),
            ("its result, after the returned place is assigned", "h.a = mk(3)\n        " + inner.replace("@L", ""), True)):
        yield (f"a lambda in the defer / {name}", stale,
               f"{HEADER}func f(var h: Holder) -> *Cell {{\n    defer {{\n        {late}\n    }}\n    return h.a.cell()\n}}\n"
               f"func main() {{\n    {LOCAL}\n    val p = f(h)\n    println(\"{{p.v}}\")\n}}\n")


STOPPED = ("getter", "a method", "a lambda in the defer")


def call(cmd, cwd):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)


def cell(ironc, tmp, k, name, stale, source):
    path, exe = os.path.join(tmp, f"p{k}.iron"), os.path.join(tmp, f"p{k}")
    with open(path, "w") as f:
        f.write(source)
    built = call([ironc, "build", "--borrow-check=off", path, "-o", exe], tmp)
    if built.returncode != 0:
        return name, "does not build: " + (built.stdout + built.stderr)[:600]
    ran = call([exe], tmp)
    os.remove(exe)
    stopped = ran.returncode != 0
    if stopped and "stale pointer dereference" not in ran.stdout + ran.stderr:
        return name, f"ended with {ran.returncode}: {ran.stderr[:300]}"
    if stale and not stopped:
        return name, "the cell says the pointer is stale, and the program runs to its end"
    if stopped and not stale and name.split(" / ")[0] not in STOPPED:
        return name, "stopped at run time, and the pointer is good"
    for mode in ("on", "strict"):
        got = call([ironc, "check", f"--borrow-check={mode}", path], tmp)
        text = got.stdout + got.stderr
        rejected = got.returncode != 0
        if rejected and "E0376" not in text:
            return name, f"{mode}: rejected for another reason: {text[:400]}"
        if rejected != stale:
            what = "accepted, and the pointer is stale" if stale else "rejected, and the pointer is good"
            return name, f"{mode}: {what}\n{text[:700]}"
    return name, "stale" if stale else "stopped" if stopped else "good"


def main():
    ironc = os.path.abspath(sys.argv[1])
    part = sys.argv[2] if len(sys.argv) > 2 else ""
    cells = [p for p in programs() if part in p[0]]
    bad = 0
    count = {"stale": 0, "good": 0, "stopped": 0}
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(
            int(os.environ.get("IRON_TEST_JOBS", "4"))) as pool:
        for job in [pool.submit(cell, ironc, tmp, k, *p) for k, p in enumerate(cells)]:
            name, verdict = job.result()
            if verdict in count:
                count[verdict] += 1
            else:
                bad += 1
                print(f"FAIL {name}: {verdict}")
    print(f"{len(cells)} programs: {count['stale']} stale and rejected, {count['good']} good and accepted, "
          f"{count['stopped']} good, accepted and stopped at run time (#2125), {bad} wrong")
    return 1 if bad or not cells else 0


if __name__ == "__main__":
    sys.exit(main())
