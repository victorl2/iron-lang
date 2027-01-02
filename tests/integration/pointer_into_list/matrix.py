#!/usr/bin/env python3
"""An address `Ptr.of` made in the buffer of a list or in a `shared` object,
whose memory goes while it is in use (#4372): by a later operand of the
operation that was given the address, or by the function that was called
through it, which uses it again. The program stops with a message. Where
nothing at the address moves or leaves, or nothing uses it afterwards, the
program runs and gives what is written here.

One program holds every cell and is built once, with the borrow checker off
(with it on, an unchecked pointer is E0374). Each cell runs under valgrind.

    matrix.py IRONC [-j N] [--only TEXT] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")
BLOCK = "iron: memory was freed while a pointer into it is in use"
LIST = "iron: list changed while a pointer to one of its elements is in use"
VECTOR = "iron: an element left its bounded vector while a pointer to it is in use"
SHARED = "iron: a shared object was released while a pointer into it is in use"

HEAD = """
import os
interface Shape { func more(w: Int) -> Int }
object Plain {
    var k: Int
    init(k: Int) { self.k = k }
    func lambda(w: Int) -> Int {
        return after(w, func() -> Int {
            self.k += 1
            return self.k
        })
    }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
    func own(w: Int) -> Int {
        act(w)
        self.k += 1
        return self.k
    }
}
//iron:align=64
object Wide {
    var k: Int
    init(k: Int) { self.k = k }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
    func own(w: Int) -> Int {
        act(w)
        self.k += 1
        return self.k
    }
}
object Item impl Shape {
    var k: Int
    var xs: [Int]
    var o: Int?
    var p: Plain
    var a: [Int; 2]
    init(k: Int) {
        self.k = k
        self.xs = [k]
        self.a = [k, k]
        self.o = k
        self.p = Plain(k)
    }
    func add(n: Int) -> Int {
        self.k += n
        return self.k
    }
    readonly func sum(n: Int) -> Int { return self.k + self.xs[0] + n }
    func own(w: Int) -> Int {
        act(w)
        self.k += 1
        return self.k
    }
    func more(w: Int) -> Int {
        act(w)
        self.k += 1
        return self.k
    }
    func through(w: Int) -> Int {
        val a = self.p.own(w)
        return a + self.k
    }
    func rounds(w: Int) -> Int {
        for i in range(3) {
            self.k += 1
            if i == 1 { act(w) }
        }
        return self.k
    }
    func branch(w: Int) -> Int {
        if w == 0 { act(w) } else { self.k += 1 }
        if w == 0 { return 7 }
        return self.k
    }
    func last(w: Int) -> Int {
        val r = self.k
        act(w)
        return r
    }
    func early(w: Int) -> Int {
        val p = self.p
        act(w)
        return p.k
    }
    func lambda(w: Int) -> Int {
        return after(w, func() -> Int {
            self.k += 1
            return self.k
        })
    }
    func inside(w: Int) -> Int {
        return after(99, func() -> Int {
            act(w)
            self.k += 1
            return self.k
        })
    }
    func array(w: Int) -> Int { return first(self.a, w) }
    func write(w: Int) {
        act(w)
        self.xs.push(1)
    }
}
object Node {
    var c: Item
    var l: [Item]
    var fa: [Item; 2]
    init(k: Int) {
        self.c = Item(k)
        self.l = [Item(k)]
        self.fa = [Item(k), Item(k)]
    }
}
object Dot impl Shape {
    var k: Int
    init(k: Int) { self.k = k }
    func more(w: Int) -> Int {
        act(w)
        self.k += 1
        return self.k
    }
}
object Drawn {
    var s: Shape
    init(s: Shape) { self.s = s.copy() }
}
nocopy object Lone {
    var k: Int
    init(k: Int) { self.k = k }
    readonly func plus(n: Int) -> Int { return self.k + n }
}
nocopy object Hold {
    var l: Lone
    var o: Lone?
    init(k: Int) {
        self.l = Lone(k)
        self.o = Lone(k)
    }
}
object Col {
    var k: Int
    var p: Plain
    init(k: Int) {
        self.k = k
        self.p = Plain(k)
    }
}
object Header {
    var x: Int
    init(x: Int) { self.x = x }
    func own(w: Int) -> Int {
        act(w)
        self.x += 1
        return self.x
    }
}
var zs: [Hold] = [Hold(3)]
var cs: [Col, layout: soa] = [Col(3), Col(4)]
var head = Header(5)
var xs: [Item] = [Item(3), Item(4)]
var ps: [Plain] = [Plain(3), Plain(4)]
var ws: [Wide] = [Wide(3), Wide(4)]
var ns: [Int] = [3, 4]
var ss: [String] = ["a{1}", "b{2}"]
var ls: [Lone] = [Lone(3), Lone(4)]
var ds: [Drawn] = [Drawn(Dot(3)), Drawn(Item(3))]
var h = shared Node(3)
var hs: [Node] = [Node(3)]
var nest: [[Item]] = [[Item(3)]]
var bv: [Item; <=4] = [Item(3), Item(4)]
var spare: [Item] = []
func act(w: Int) -> Int {
    if w == 0 { for i in range(100) { xs.push(Item(i)) } }
    if w == 1 { xs = [Item(9)] }
    if w == 2 { xs.clear() }
    if w == 3 { xs.pop() }
    if w == 4 { xs.remove(0) }
    if w == 5 { for i in range(100) { ps.push(Plain(i)) } }
    if w == 6 { ps = [Plain(9)] }
    if w == 7 { ps.clear() }
    if w == 8 { h = shared Node(8) }
    if w == 9 { h.l = [Item(9)] }
    if w == 10 { for i in range(100) { hs.push(Node(i)) } }
    if w == 11 { nest = [[Item(9)]] }
    if w == 12 { nest[0].clear() }
    if w == 13 { for i in range(100) { ns.push(i) } }
    if w == 14 { ns.pop() }
    if w == 15 { spare = xs.take() }
    if w == 16 { xs.insert(0, Item(7)) }
    if w == 17 { for i in range(100) { ss.push("{i}") } }
    if w == 18 { nest.pop() }
    if w == 19 { xs[0] = Item(50) }
    if w == 20 { for i in range(100) { nest.push([Item(i)]) } }
    if w == 21 { for i in range(100) { ws.push(Wide(i)) } }
    if w == 22 { ws = [Wide(9)] }
    if w == 23 { ps.pop() }
    if w == 24 { bv.pop() }
    if w == 25 {
        xs.pop()
        xs.push(Item(5))
    }
    if w == 26 { for i in range(100) { ls.push(Lone(i)) } }
    if w == 27 { ss.clear() }
    if w == 28 { for i in range(100) { ds.push(Drawn(Dot(i))) } }
    if w == 29 { ds = [Drawn(Dot(9))] }
    if w == 30 { zs = [Hold(9)] }
    if w == 31 { ns = [7] }
    if w == 32 { cs.pop() }
    if w == 33 { cs.remove(0) }
    if w == 34 { cs.clear() }
    if w == 35 { for i in range(100) { cs.push(Col(i)) } }
    if w == 36 { bv.clear() }
    if w == 37 { bv.remove(0) }
    return 1
}
func after(w: Int, f: func() -> Int) -> Int {
    act(w)
    return f()
}
func first(a: [Int; 2], w: Int) -> Int {
    act(w)
    return a[1]
}
func look(p: Lone, w: Int) -> Int {
    act(w)
    return p.k
}
func look_first(p: Lone, w: Int) -> Int {
    val k = p.k
    act(w)
    return k
}
func look_deeper(p: Lone, w: Int) -> Int { return look(p, w) }
func look_maybe(p: Lone?, w: Int) -> Int {
    act(w)
    if p != null { return p.k }
    return 0
}
func swapped(w: Int) -> Result[Int, String] {
    if w < 0 { return Result.Err("none") }
    act(w)
    return Result.Ok(1)
}
func bump(var n: Int, k: Int) -> Int {
    n += k
    return n
}
func later(var n: Int, w: Int) -> Int {
    return after(w, func() -> Int {
        n += 1
        return n
    })
}
func bump_after(var n: Int, w: Int) -> Int {
    act(w)
    n += 1
    return n
}
func only(var n: Int, w: Int) -> Int {
    n += 1
    act(w)
    return 7
}
func some(var o: Int?, w: Int) -> Int {
    if o != null { return only(o, w) }
    return 0
}
func grown(var l: [Int], w: Int) -> Int {
    act(w)
    l.push(1)
    return l.len()
}
func draw(var s: Shape, w: Int) -> Int {
    act(w)
    return s.more(-1)
}
func see(p: *unchecked Item, n: Int) -> Int { return p.k + n }
func num(p: *unchecked Int, n: Int) -> Int { return Ptr.diff(p, p) + n }
func text(p: *unchecked String, n: Int) -> Int { return Ptr.diff(p, p) + n }
func call(f: func(Int) -> Int, p: *unchecked Item) -> Int { return p.add(f(0)) }
"""

N = "val p = Ptr.of(xs[0])\n    "
ROOM = "for i in range(3) { xs.push(Item(i)) }\n    "
# name: (the body of a function that returns a Result[Int, String], what it
# prints or how it stops). `=` prints an expression.
CELLS = {
    # a later operand
    "operand, grows": ("= Ptr.of(xs[0]).add(act(0))", LIST),
    "operand, replaced": ("= Ptr.of(xs[0]).add(act(1))", LIST),
    "operand, cleared": ("= Ptr.of(xs[0]).add(act(2))", LIST),
    "operand, pops another": ("= Ptr.of(xs[0]).add(act(3))", "4"),
    "operand, pops it": ("= Ptr.of(xs[1]).add(act(3))", LIST),
    "operand, removes, the slot stays": ("= Ptr.of(xs[0]).add(act(4))", "5"),
    "operand, removes, the last slot": ("= Ptr.of(xs[1]).add(act(4))", LIST),
    "operand, given another value": ("= Ptr.of(xs[0]).add(act(19))", "51"),
    "operand, the list is moved": ("= Ptr.of(xs[0]).add(act(15))", "4"),
    "operand, grows with room": (ROOM + "= Ptr.of(xs[0]).add(act(16))", "8"),
    "operand, plain, grows": ("= Ptr.of(ps[0]).add(act(5))", LIST),
    "operand, plain, replaced": ("= Ptr.of(ps[0]).add(act(6))", LIST),
    "operand, plain, cleared": ("= Ptr.of(ps[0]).add(act(7))", LIST),
    "operand, aligned, grows": ("= Ptr.of(ws[1]).add(act(21))", LIST),
    "operand, aligned, replaced": ("= Ptr.of(ws[1]).add(act(22))", LIST),
    "operand, another list": ("= Ptr.of(xs[0]).add(act(5))", "4"),
    "operand, borrowed": ("= Ptr.of(ls[0]).plus(act(26))", LIST),
    "operand, a part": ("= Ptr.of(xs[0].p).add(act(0))", LIST),
    "operand, a part of a pointer": ("= Ptr.of(xs[0]).p.add(act(0))", LIST),
    "operand, a name": (N + "= p.add(act(0))", LIST),
    "operand, cast": (N + "val v = Ptr.cast[Void](p)\n    = Ptr.cast[Item](v).add(act(0))", LIST),
    "operand, pointer parameter": ("= call(act, Ptr.of(xs[0]))", LIST),
    "operand, field of a list": ("= Ptr.of(h.l[0]).add(act(9))", LIST),
    "operand, list in a list": ("= Ptr.of(nest[0][0]).add(act(11))", LIST),
    "operand, list in a list, cleared": ("= Ptr.of(nest[0][0]).add(act(12))", LIST),
    "operand, list in a list, popped": ("= Ptr.of(nest[0][0]).add(act(18))", LIST),
    "operand, list in a list, the outer grows": ("= Ptr.of(nest[0][0]).add(act(20))", "4"),
    "operand, element of an array": ("= Ptr.of(hs[0].fa[1]).add(act(10))", LIST),
    "operand, shared": ("= Ptr.of(h.c).add(act(8))", SHARED),
    "operand, list of a shared": ("= Ptr.of(h.l[0]).add(act(8))", LIST),
    "operand, shared, kept": ("val k = h\n    = Ptr.of(h.c).add(act(8)) + k.c.k", "8"),
    "operand, shared, weak left": ("val w = h.weak()\n    = Ptr.of(h.c).add(act(8))", SHARED),
    "operand, local list": ("val l = [Item(3)]\n    = Ptr.of(l[0]).add(act(0))", "4"),
    "operand, by its own push": ("var l = [1, 2]\n    = Ptr.of(xs[0]).add(grown(l, 1))", LIST),
    # arguments
    "pointer argument": ("= see(Ptr.of(xs[0]), act(0))", LIST),
    "pointer argument, a number": ("= num(Ptr.of(ns[0]), act(13))", LIST),
    "pointer argument, a number popped": ("= num(Ptr.of(ns[1]), act(14))", LIST),
    "pointer argument, a String": ("= text(Ptr.of(ss[0]), act(17))", LIST),
    "pointer argument, Strings cleared": ("= text(Ptr.of(ss[0]), act(27))", LIST),
    "var argument": ("= bump(Ptr.of(xs[0]).k, act(0))", LIST),
    "var argument, optional": ("= some(Ptr.of(xs[0]).o, 0)", "7"),
    "var argument, optional, replaced": ("= some(Ptr.of(xs[0]).o, 1)", "7"),
    # the function that is called through it
    "callee, grows": ("= Ptr.of(xs[0]).own(0)", LIST),
    "callee, replaced": ("= Ptr.of(xs[0]).own(1)", LIST),
    "callee, cleared": ("= Ptr.of(xs[0]).own(2)", LIST),
    "callee, pops another": ("= Ptr.of(xs[0]).own(3)", "4"),
    "callee, pops it": ("= Ptr.of(xs[1]).own(3)", LIST),
    "callee, pops it and pushes": ("= Ptr.of(xs[1]).own(25)", LIST),
    "callee, given another value": ("= Ptr.of(xs[0]).own(19)", "51"),
    "callee, the list is moved": ("= Ptr.of(xs[0]).own(15)", "4"),
    "callee, grows with room": (ROOM + "= Ptr.of(xs[0]).own(16)", "8"),
    "callee, plain, grows": ("= Ptr.of(ps[0]).own(5)", LIST),
    "callee, plain, replaced": ("= Ptr.of(ps[0]).own(6)", LIST),
    "callee, plain, cleared": ("= Ptr.of(ps[0]).own(7)", LIST),
    "callee, plain, popped": ("= Ptr.of(ps[1]).own(23)", LIST),
    "callee, aligned, grows": ("= Ptr.of(ws[1]).own(21)", LIST),
    "callee, aligned, replaced": ("= Ptr.of(ws[1]).own(22)", LIST),
    "callee, another list": ("= Ptr.of(xs[0]).own(5)", "4"),
    "callee, last": ("= Ptr.of(xs[0]).last(0)", "3"),
    "callee, last, replaced": ("= Ptr.of(xs[0]).last(1)", "3"),
    "callee, writes its list": ("Ptr.of(xs[0]).write(0)", LIST),
    "callee, two levels": ("= Ptr.of(xs[0]).through(0)", LIST),
    "callee, two levels, a part": ("= Ptr.of(xs[0].p).own(0)", LIST),
    "callee, next round": ("= Ptr.of(xs[0]).rounds(0)", LIST),
    "callee, the other branch": ("= Ptr.of(xs[0]).branch(0)", "7"),
    "callee, var parameter": ("= bump_after(Ptr.of(xs[0]).k, 0)", LIST),
    "callee, var list": ("= grown(Ptr.of(xs[0]).xs, 0)", LIST),
    "callee, interface, grows": ("= Ptr.of(ds[0].s).more(28)", LIST),
    "callee, interface, replaced": ("= Ptr.of(ds[0].s).more(29)", LIST),
    "callee, interface, a large one, grows": ("= Ptr.of(ds[1].s).more(28)", "4"),
    "callee, interface, a large one, replaced": ("= Ptr.of(ds[1].s).more(29)", BLOCK),
    "callee, var interface, grows": ("= draw(Ptr.of(ds[0]).s, 28)", LIST),
    "operand, interface": ("= Ptr.of(ds[0].s).more(act(28))", LIST),
    "operand, interface, a large one": ("= Ptr.of(ds[1].s).more(act(29))", LIST),
    "callee, field of a list": ("= Ptr.of(h.l[0]).own(9)", LIST),
    "callee, list in a list": ("= Ptr.of(nest[0][0]).own(11)", LIST),
    "callee, list in a list, popped": ("= Ptr.of(nest[0][0]).own(18)", LIST),
    "callee, list in a list, the outer grows": ("= Ptr.of(nest[0][0]).own(20)", "4"),
    "callee, element of an array": ("= Ptr.of(hs[0].fa[1]).own(10)", LIST),
    "callee, shared": ("= Ptr.of(h.c).own(8)", SHARED),
    "callee, list of a shared": ("= Ptr.of(h.l[0]).own(8)", LIST),
    "callee, shared, kept": ("val k = h\n    = Ptr.of(h.c).own(8) + k.c.k", "8"),
    "callee, cast": (N + "val v = Ptr.cast[Void](p)\n    = Ptr.cast[Item](v).own(0)", LIST),
    "callee, a part read before": ("= Ptr.of(xs[0]).early(0)", "3"),
    "callee, a lambda uses it": ("= Ptr.of(xs[0]).lambda(0)", LIST),
    "callee, a lambda uses it, room": (ROOM + "= Ptr.of(xs[0]).lambda(16)", "8"),
    "callee, a lambda uses it, columns": ("= Ptr.of(cs[1].p).lambda(32)", LIST),
    "callee, a lambda uses it, vector": ("= Ptr.of(bv[1]).lambda(24)", VECTOR),
    "callee, a lambda uses it, shared": ("= Ptr.of(h.c).lambda(8)", SHARED),
    "callee, a lambda uses a var parameter": ("= later(Ptr.of(xs[0]).k, 0)", LIST),
    "callee, a lambda frees and uses it": ("= Ptr.of(xs[0]).inside(0)", LIST),
    "callee, an array in it": ("= Ptr.of(xs[0]).array(0)", "3"),
    "callee, an array given": ("= first(Ptr.of(xs[0]).a, 0)", "3"),
    "callee, borrowed": ("= look(Ptr.of(zs[0]).l, 30)", LIST),
    "callee, borrowed, used before": ("= look_first(Ptr.of(zs[0]).l, 30)", "3"),
    "callee, borrowed, two levels": ("= look_deeper(Ptr.of(zs[0]).l, 30)", LIST),
    "callee, borrowed optional": ("= look_maybe(Ptr.of(zs[0]).o, 30)", LIST),
    "callee, cast to another type": ("= Ptr.cast[Header](Ptr.of(ns[0])).own(31)", LIST),
    "callee, cast to one Ptr.of is used on": ("val x = Ptr.of(head).x\n    = Ptr.cast[Header](Ptr.of(ns[0])).own(31) + x", LIST),
    # a list kept in columns, and a bounded vector
    "columns, operand, popped": ("= Ptr.of(cs[1].p).add(act(32))", LIST),
    "columns, operand, removed": ("= Ptr.of(cs[1].p).add(act(33))", LIST),
    "columns, operand, cleared": ("= Ptr.of(cs[0].p).add(act(34))", LIST),
    "columns, operand, grows": ("= Ptr.of(cs[0].p).add(act(35))", BLOCK),
    "columns, operand, pops another": ("= Ptr.of(cs[0].p).add(act(32))", "4"),
    "columns, callee, popped": ("= Ptr.of(cs[1].p).own(32)", LIST),
    "columns, callee, cleared": ("= Ptr.of(cs[0].p).own(34)", LIST),
    "vector, operand, popped": ("= Ptr.of(bv[1]).add(act(24))", VECTOR),
    "vector, operand, cleared": ("= Ptr.of(bv[0]).add(act(36))", VECTOR),
    "vector, operand, removed": ("= Ptr.of(bv[1]).add(act(37))", VECTOR),
    "vector, operand, pops another": ("= Ptr.of(bv[0]).add(act(24))", "4"),
    "vector, callee, popped": ("= Ptr.of(bv[1]).own(24)", VECTOR),
    "vector, callee, pops another": ("= Ptr.of(bv[0]).own(24)", "4"),
    # the twins without a pointer stop the same way
    "element, operand": ("= xs[0].add(act(0))", LIST),
    "element, callee": ("= xs[0].own(0)", LIST),
    # assignments
    "assign, a name": (N + "p.k = act(0)", LIST),
    "assign": ("Ptr.of(xs[0]).k = act(0)\n    = xs[0].k", "1"),
    "assign, room": (ROOM + N + "p.k = act(16)\n    = xs[0].k", "1"),
    "add": ("Ptr.of(xs[0]).k += act(0)", LIST),
    "add, a name": (N + "p.k += act(0)", LIST),
    "index": ("Ptr.of(xs[0]).xs[act(0) - 1] = 5", LIST),
    # a `try` that leaves the function gives the pin back
    "try": ("= Ptr.of(xs[0]).add(try swapped(0))", LIST),
    "try, leaves": ("= Ptr.of(xs[0]).add(try swapped(-1))", "Err none"),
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
        # What was pinned is given back: what it was in can go afterwards.
        arms.append("    if cell == \"%d\" {\n        match cell%d() {\n            Ok(v) -> { println(\"Ok {v} / {xs.len()}\") }\n"
                    "            Err(e) -> { println(\"Err {e}\") }\n        }\n        act(0)\n        act(1)\n        act(8)\n"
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
        print("pointer_into_list: %d wrong of %d" % (len(fails), len(jobs)))
        return 1
    stops = sum(w.startswith("iron: ") for _, _, _, w in jobs)
    print("pointer_into_list OK: %d cells, %d stop%s" % (len(jobs), stops, "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
