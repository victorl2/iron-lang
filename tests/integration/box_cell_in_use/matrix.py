#!/usr/bin/env python3
"""An operation that was given an address in a `Box`, whose later operand
frees the `Box` (#4363).

The operation has the address of what `unwrap()` leads to, or of a part of it
(a receiver a method changes or borrows, a `var` parameter, a pointer, a table
that is added to, the target of an assignment), and would go on with it in
freed memory. The program stops with a message instead. Where the operand
frees something else, or the operation only reads a number it took before, the
program runs and gives what is written here.

One program holds every cell and is built once, with the borrow checker off
(with it on, an unchecked pointer is E0374). Each cell runs under valgrind.

    matrix.py IRONC [-j N] [--only TEXT] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")
STOP = "iron: a Box was freed while a pointer into it is in use"
LIST = "iron: list changed while a pointer to one of its elements is in use"

HEAD = """
import os
object Plain {
    var k: Int
    init(k: Int) { self.k = k }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
}
object Item {
    var k: Int
    var xs: [Int]
    init(k: Int) {
        self.k = k
        self.xs = [k]
    }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
}
nocopy object Lone {
    var k: Int
    init(k: Int) { self.k = k }
    readonly func plus(n: Int) -> Int { return self.k + n }
}
object Behind {
    var fo: [Plain; 3]
    init(k: Int) { self.fo = [Plain(k), Plain(k), Plain(k)] }
}
enum Color {
    Red,
    Green,
}
object Rich {
    var xs: [Int]
    var p: Plain
    var c: Color
    var o: Int?
    var a: [Int; 2]
    init(k: Int) {
        self.xs = [k]
        self.p = Plain(k)
        self.c = Color.Green
        self.o = k
        self.a = [k, k]
    }
}
interface Shape { func more(n: Int) -> Int }
object Dot impl Shape {
    var k: Int
    var xs: [Int]
    init(k: Int) {
        self.k = k
        self.xs = [k]
    }
    func more(n: Int) -> Int {
        self.k += n
        return self.k
    }
}
object Node {
    var k: Int
    var xs: [Int]
    var m: Map[Int, Int]
    var fx: [Int; 3]
    var bx: [Int; <=4]
    var fp: [Plain; 3]
    var fi: [Item; 3]
    var rows: [Item]
    var c: Item
    var n: Lone
    var h: shared Behind
    var next: Box[Plain]
    var nn: [Lone; 2]
    var ss: [Shape]
    var fq: [*unchecked Plain; 2]
    var fl: [Link; 2]
    var fr: [Rich; 2]
    init(k: Int) {
        self.k = k
        self.xs = [k, k, k]
        self.m = Map[Int, Int]()
        self.fx = [k, k, k]
        self.bx = [k, k, k]
        self.fp = [Plain(k), Plain(k), Plain(k)]
        self.fi = [Item(k), Item(k), Item(k)]
        self.rows = [Item(k), Item(k), Item(k)]
        self.c = Item(k)
        self.n = Lone(k)
        self.h = shared Behind(k)
        self.next = Box[Plain](Plain(k))
        self.nn = [Lone(k), Lone(k)]
        self.ss = [Dot(k), Dot(k)]
        self.fq = [far.unwrap(), far.unwrap()]
        self.fl = [Link(far.unwrap()), Link(far.unwrap())]
        self.fr = [Rich(k), Rich(k)]
    }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
}
object Holder { val q: *unchecked Node }
object Link { val q: *unchecked Plain }
var far = Box[Plain](Plain(5))
var g = Box[Node](Node(3))
var gs = Box[Shape](Dot(3))
var bb = Box[Box[Plain]](Box[Plain](Plain(3)))
var gp: *unchecked Item = Ptr.of(g.unwrap().c)
func swap() -> Int {
    g = Box[Node](Node(8))
    return 1
}
func end() -> Int {
    g.free()
    return 1
}
func swap_shape() -> Int {
    gs = Box[Shape](Dot(8))
    return 1
}
func swap_outer() -> Int {
    bb = Box[Box[Plain]](Box[Plain](Plain(8)))
    return 1
}
func end_inner() -> Int {
    bb.unwrap().free()
    return 1
}
func swap_next() -> Int {
    g.unwrap().next = Box[Plain](Plain(8))
    return 1
}
func swap_handle() -> Int {
    g.unwrap().h = shared Behind(8)
    return 1
}
func swap_pointer() -> Int {
    g = Box[Node](Node(8))
    gp = Ptr.of(g.unwrap().c)
    return 1
}
func write() -> Int {
    g.unwrap().k = 50
    return 1
}
func grow() -> Int {
    for i in range(40) { g.unwrap().xs.push(i) }
    return 1
}
func other() -> Int {
    g.unwrap().xs = [7, 7, 7]
    return 1
}
func grow_rows() -> Int {
    for i in range(40) { g.unwrap().rows.push(Item(i)) }
    return 1
}
func swapped(k: Int) -> Result[Int, String] {
    if k == 0 { return Result.Err("none") }
    g = Box[Node](Node(8))
    return Result.Ok(1)
}
func end_of(var b: Box[Plain]) -> Int {
    b.free()
    return 1
}
func bump(var n: Int, k: Int) -> Int {
    n += k
    return n
}
func grown(var xs: [Int], k: Int) -> Int {
    xs.push(k)
    return xs.len()
}
func see(p: *unchecked Item, n: Int) -> Int { return p.k + n }
func bump_to(var p: *unchecked Node) -> Int {
    g = Box[Node](Node(8))
    p = g.unwrap()
    return 1
}
func lone(a: Lone, n: Int) -> Int { return a.k + n }
func some(o: Int?) -> Int {
    if o != null { return o }
    return 0
}
func plain(a: Plain) -> Int { return a.k }
func code(c: Color) -> Int {
    if c == Color.Green { return 2 }
    return 1
}
func sum(a: Item) -> Int { return a.k + a.xs[0] }
func state() -> String { return "{g.unwrap().k} {g.unwrap().xs[1]} {g.unwrap().xs.len()} {g.unwrap().fx[1]} {g.unwrap().rows[1].k}" }
"""

P = "val p = g.unwrap()\n    "
# name: (the body of a function that returns a Result[Int, String], what it
# prints or how it stops). `=` prints an expression.
CELLS = {
    # receivers
    "receiver": ("= g.unwrap().add(swap())", STOP),
    "receiver, free()": ("= g.unwrap().add(end())", STOP),
    "receiver, a part": ("= g.unwrap().c.add(swap())", STOP),
    "receiver, borrowed": ("= g.unwrap().n.plus(swap())", STOP),
    "receiver, interface": ("= gs.unwrap().more(swap_shape())", STOP),
    "receiver, box in a box": ("= bb.unwrap().unwrap().add(swap_outer())", STOP),
    "receiver, the inner box": ("= bb.unwrap().unwrap().add(end_inner())", STOP),
    "receiver, box in the object": ("= g.unwrap().next.unwrap().add(swap())", STOP),
    "receiver, that box replaced": ("= g.unwrap().next.unwrap().add(swap_next())", STOP),
    "receiver, a name": (P + "= p.add(swap())", STOP),
    "receiver, a local box": ("val b = Box[Plain](Plain(3))\n    = b.unwrap().add(swap())", "4"),
    "receiver, a local box freed": ("var b = Box[Plain](Plain(3))\n    = b.unwrap().add(end_of(b))", STOP),
    "receiver, another box replaced": ("= g.unwrap().add(swap_next())", "4"),
    "receiver, written": ("= g.unwrap().add(write())", "51"),
    "receiver, element": ("= g.unwrap().fp[swap()].add(1)", STOP),
    "receiver, element of a list": ("= g.unwrap().rows[swap()].add(1)", LIST),
    "receiver, element behind a handle": ("= g.unwrap().h.fo[swap_handle()].add(1)", "9"),
    "receiver, element behind that handle": ("= g.unwrap().h.fo[swap()].add(1)", STOP),
    "receiver, element, a name": (P + "= p.fp[swap()].add(1)", STOP),
    # arguments and operations of lists and tables
    "var argument": ("= bump(g.unwrap().k, swap())", STOP),
    "var argument, list": ("= grown(g.unwrap().xs, swap())", STOP),
    "var argument, element": ("= bump(g.unwrap().fx[swap()], 1)", STOP),
    "pointer argument": ("= see(Ptr.of(g.unwrap().c), swap())", STOP),
    "pointer argument, a name": ("val p = Ptr.of(g.unwrap().c)\n    = see(p, swap())", STOP),
    "var argument, behind a handle": ("= bump(g.unwrap().h.fo[0].k, swap())", "4"),
    "var argument, element behind a handle": ("= bump(g.unwrap().h.fo[swap_handle()].k, 1)", "9"),
    "var argument, element, a name": (P + "= bump(p.fx[swap()], 1)", STOP),
    "borrowed argument, element": ("= lone(g.unwrap().nn[swap()], 1)", STOP),
    "place indexed by a read, receiver": ("var a = [Plain(1), Plain(2), Plain(3), Plain(4)]\n    = a[g.unwrap().fx[swap()]].add(1)", "5"),
    "place indexed by a read, field of an element":
        ("var a = [Plain(1), Plain(2), Plain(3), Plain(4)]\n    = a[g.unwrap().fp[swap()].k].add(1)", "5"),
    "place indexed by a read, var argument":
        ("var a = [Plain(1), Plain(2), Plain(3), Plain(4)]\n    = bump(a[g.unwrap().fx[swap()]].k, 1)", "5"),
    "place indexed by a read, assigned":
        ("var a = [Plain(1), Plain(2), Plain(3), Plain(4)]\n    a[g.unwrap().fx[swap()]].k = 9\n    = a[3].k", "9"),
    "pointer out of an element, assigned": ("g.unwrap().fq[swap()].k = 7\n    = far.unwrap().k", "7"),
    "pointer out of an element, receiver": ("far.unwrap().k = 5\n    = g.unwrap().fq[swap()].add(1)", "6"),
    "pointer out of an element, var argument": ("far.unwrap().k = 5\n    = bump(g.unwrap().fq[swap()].k, 1)", "6"),
    "pointer out of a field of an element": ("g.unwrap().fl[swap()].q.k = 7\n    = far.unwrap().k", "7"),
    "read, slice": ("= g.unwrap().fp[swap()..2].len()", "1"),
    "set": ("g.unwrap().xs.set(0, swap())\n    = g.unwrap().xs[0]", "1"),
    "set, unchecked": ("g.unwrap().xs.set_unchecked(0, swap())\n    = g.unwrap().xs[0]", "1"),
    "set, unchecked, index": ("g.unwrap().xs.set_unchecked(swap() - 1, 5)\n    = g.unwrap().xs[0]", "5"),
    "set, interface": ("g.unwrap().ss.set(0, Dot(swap()))\n    = g.unwrap().ss[0].more(0)", "1"),
    "set, interface, index": ("g.unwrap().ss.set(swap(), Dot(5))\n    = g.unwrap().ss[1].more(0)", "5"),
    "set, a name": (P + "p.xs.set(0, swap())", STOP),
    "set, unchecked, a name": (P + "p.xs.set_unchecked(0, swap())", STOP),
    "set, interface, a name": (P + "p.ss.set(0, Dot(swap()))", STOP),
    "push": ("g.unwrap().xs.push(swap())", STOP),
    "insert": ("g.unwrap().xs.insert(0, swap())", STOP),
    "put": ("g.unwrap().m.put(1, swap())", STOP),
    "push, element": ("g.unwrap().fi[swap()].xs.push(1)", STOP),
    # reads of an element
    "read, number": ("= g.unwrap().fx[swap()]", "3"),
    "read, number in an object": ("= g.unwrap().fi[swap()].k", "3"),
    "read, a name": (P + "= p.fx[swap()]", STOP),
    "read, a name, by get": (P + "= p.fp.get(swap()).k", STOP),
    "read, a name, slice": (P + "= p.fp[swap()..2].len()", STOP),
    "read, a name in a field": ("val h = Holder(g.unwrap())\n    = h.q.fx[swap()]", STOP),
    "read, plain object": ("= plain(g.unwrap().fr[swap()].p)", "3"),
    "read, enum": ("= code(g.unwrap().fr[swap()].c)", "2"),
    "read, optional": ("= some(g.unwrap().fr[swap()].o)", "3"),
    "read, element of an array": ("= g.unwrap().fr[swap()].a[1]", "3"),
    "read, by get": ("= g.unwrap().fi.get(swap()).k", "3"),
    "read, through a list": ("= g.unwrap().fi[swap()].xs[0]", STOP),
    "read, by get, through a list": ("= g.unwrap().fi.get(swap()).xs[0]", STOP),
    "read, lent": ("= sum(g.unwrap().fi[swap()])", STOP),
    # assignments
    "assign": ("g.unwrap().k = swap()\n    = g.unwrap().k", "1"),
    "assign, a name": (P + "p.k = swap()", STOP),
    "assign, a name, element": (P + "p.xs[0] = swap()", STOP),
    "assign, a var": ("var p = g.unwrap()\n    p.k = swap()", STOP),
    "assign, a var given another": ("var p = g.unwrap()\n    p.k = bump_to(p)\n    = p.k", "1"),
    "assign, a name in a field": ("val h = Holder(g.unwrap())\n    h.q.k = swap()", STOP),
    "assign, a name, its element": (P + "p.fp[swap()].k = 5", STOP),
    "assign, element behind a handle": ("g.unwrap().h.fo[swap_handle()].k = 5\n    = g.unwrap().h.fo[1].k", "5"),
    "assign, a var that follows": ("gp.k = swap_pointer()\n    = gp.k", "1"),
    "assign, field of an element": ("g.unwrap().fp[swap()].k = 5", STOP),
    "add": ("g.unwrap().k += swap()", STOP),
    "add, a name": (P + "p.k += swap()", STOP),
    "add, a part": ("g.unwrap().c.k += swap()", STOP),
    "add, element": ("g.unwrap().xs[0] += swap()", STOP),
    "add, field of an element": ("g.unwrap().fp[swap()].k += 5", STOP),
    "index": ("g.unwrap().xs[swap()] = 5", STOP),
    "index, array": ("g.unwrap().fx[swap()] = 5", STOP),
    "index, bounded vector": ("g.unwrap().bx[swap()] = 5", STOP),
    "index, add": ("g.unwrap().xs[swap()] += 5", STOP),
    "index, a name": (P + "p.fx[swap()] = 5", STOP),
    "index, the list grows": ("g.unwrap().xs[grow()] = 5", "Ok 0 / 3 5 43 3 3"),
    "index, add, the list grows": ("g.unwrap().xs[grow()] += 5", "Ok 0 / 3 8 43 3 3"),
    "index, another list": ("g.unwrap().xs[other()] = 5", "Ok 0 / 3 5 3 3 3"),
    "index, a row moves": ("g.unwrap().rows[1].xs[grow_rows() - 1] = 5\n    = g.unwrap().rows[1].xs[0]", "5"),
    # a `try` that leaves the function gives the pin back
    "try": ("= g.unwrap().add(try swapped(1))", STOP),
    "try, leaves": ("= g.unwrap().add(try swapped(0))", "Err none"),
    "try, element": ("= g.unwrap().fp[try swapped(1)].add(1)", STOP),
    "try, element, leaves": ("= g.unwrap().fp[try swapped(0)].add(1)", "Err none"),
    "try, add": ("g.unwrap().k += try swapped(1)", STOP),
    "try, add, leaves": ("g.unwrap().k += try swapped(0)", "Err none"),
    "try, a name": (P + "p.k = try swapped(1)", STOP),
    "try, a name, leaves": (P + "p.k = try swapped(0)", "Err none"),
}


def program():
    src, arms = [HEAD], []
    for i, (body, _) in enumerate(CELLS.values()):
        if "= " in body and body.split("\n")[-1].strip().startswith("= "):
            lines = body.split("\n")
            lines[-1] = "    return Result.Ok(%s)" % lines[-1].strip()[2:]
            body = "\n".join(lines).strip()
        else:
            body += "\n    return Result.Ok(0)"
        src.append("func cell%d() -> Result[Int, String] {\n    %s\n}" % (i, body))
        # What was pinned is given back: the box can be replaced afterwards.
        arms.append("    if cell == \"%d\" {\n        match cell%d() {\n            Ok(v) -> { println(\"Ok {v} / {state()}\") }\n"
                    "            Err(e) -> { println(\"Err {e}\") }\n        }\n        g = Box[Node](Node(4))\n"
                    "        println(\"end\")\n    }" % (i, i))
    return "\n".join(src) + "\nfunc main() {\n    val cell = OS.env_or(\"CELL\", \"\")\n" + "\n".join(arms) + "\n}\n"


def check(job):
    exe, i, name, want = job
    cmd = [VALGRIND, "-q", "--error-exitcode=9", "--leak-check=full"] if VALGRIND else []
    r = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300, env=dict(os.environ, CELL=str(i)))
    stop = re.search(r"(?m)^iron: .*$", r.stderr)
    bad = re.search(r"Invalid (read|write|free)|uninitialised", r.stderr)
    if bad:
        return "%s: %s\n%s" % (name, bad.group(0), r.stderr[:1500])
    if want.startswith("iron: "):
        got = stop.group(0) if stop else r.stdout
        return None if got == want else "%s: wanted the stop %r, got %r" % (name, want, got)
    lines = r.stdout.splitlines()
    got = lines[0] if lines else ""
    right = got == want or got.startswith("Ok %s / " % want)
    if stop or r.returncode or not right or lines[-1] != "end":
        return "%s: wanted %r, got %r, exit code %d\n%s" % (name, want, r.stdout, r.returncode, r.stderr[:1500])
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--keep")
    a = ap.parse_args()
    where = a.keep or tempfile.mkdtemp()
    os.makedirs(where, exist_ok=True)
    try:
        path, exe = os.path.join(where, "cells.iron"), os.path.join(where, "cells")
        with open(path, "w") as f:
            f.write(program())
        b = subprocess.run([os.path.abspath(a.ironc), "build", "--dev", "--borrow-check=off", path, "-o", exe],
                           capture_output=True, text=True, timeout=300)
        if b.returncode:
            print("FAIL the program does not build:\n" + (b.stdout + b.stderr)[:4000])
            return 1
        jobs = [(exe, i, n, w) for i, (n, (_, w)) in enumerate(CELLS.items()) if a.only in n]
        with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
            fails = [f for f in pool.map(check, jobs) if f]
    finally:
        if not a.keep:
            shutil.rmtree(where, ignore_errors=True)
    for f in fails:
        print("FAIL " + f)
    if fails:
        print("box_cell_in_use: %d wrong of %d" % (len(fails), len(jobs)))
        return 1
    stops = sum(w.startswith("iron: ") for _, _, _, w in jobs)
    print("box_cell_in_use OK: %d cells, %d stop%s" % (len(jobs), stops, "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
