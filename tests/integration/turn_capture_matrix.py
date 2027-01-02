#!/usr/bin/env python3
"""What ends with a closure or a task, for everything it captured (#4362).

A closure has a copy of each `val` and parameter it captured, shares a `var`
with its name, and ends all of it, in the order it was captured in, when the
last one that has the closure is gone. A build without the checker follows the
turns of a parallel `for` through the `drop` blocks that run then. Each cell is
a kind of capture by a way to use the closure; the program itself says in which
order things happen (see turn_end_matrix.py, whose programs these are), and the
loop is refused when that is a race, and accepted when it is none.

LEFT: cells whose race is accepted, with the reason. One that is followed fails
the test: take it off the list.

Usage: turn_capture_matrix.py IRONC WORKDIR [-jN]
"""
import concurrent.futures
import os
import re
import sys

import turn_end_matrix

HEAD = turn_end_matrix.HEAD + '''
object V { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.k += 20 }
    drop { self.c.add(self.k + 200) } }
object G { val c: shared Log
    var k: Int
    init(c: shared Log, k: Int) { self.c = c
        self.k = k }
    copy { self.c.add(self.k + 600) }
    drop { self.c.add(self.k + 200) } }
object Fn { val f: func() -> Int
    init(f: func() -> Int) { self.f = f } }
object Fe { val f: func() -> Int
    val c: shared Log
    init(f: func() -> Int, c: shared Log) { self.f = f
        self.c = c }
    drop { self.c.add(650 + self.f()) } }
enum Ef { F(func() -> Int), N }
func run2(c: shared Log, f: func() -> Int) -> Int { c.add(651)
    return f() + f() }
func same(f: func() -> Int) -> func() -> Int { return f }
func put(var xs: [func() -> Int], f: func() -> Int) { xs.push(f) }
'''

# What the closure captures: what is declared, and what its body gives.
CAPTURES = {
    "one": ("val a = D(c, 1)", "a.k"),
    "two": ("val a = D(c, 1)|val b = D(c, 2)", "a.k + b.k"),
    "two, the other way round": ("val a = D(c, 1)|val b = D(c, 2)", "b.k + a.k"),
    "three, one that ends nothing": ("val a = D(c, 1)|val w = 4|val b = D(c, 2)|val d = D(c, 3)", "a.k + w + b.k + d.k"),
    "array": ("val a: [D; 1] = [D(c, 1)]", "a[0].k"),
    "array of two": ("val a: [D; 2] = [D(c, 1), D(c, 2)]", "a[1].k"),
    "array and one": ("val a: [D; 2] = [D(c, 1), D(c, 2)]|val b = D(c, 3)", "b.k + a[0].k"),
    "array of arrays": ("val a: [[D; 2]; 2] = [[D(c, 1), D(c, 2)], [D(c, 3), D(c, 4)]]", "a[1][0].k"),
    "array of handles": ("val a: [shared D; 2] = [shared D(c, 1), shared D(c, 2)]", "a[1].k"),
    "objects": ("val a = H(D(c, 1), D(c, 2))|val b = H(D(c, 3), D(c, 4))", "a.d.k + b.e.k"),
    "enums": ("val a = En.Two(D(c, 1), D(c, 2))|val b = En.No|val d = En.Has(D(c, 3))", "[a, b, d].len()"),
    "optionals": ("val a: D? = null|val b: D? = D(c, 2)", "[a == null, b == null].len()"),
    "handles": ("val a = shared D(c, 1)|val b = shared D(c, 2)", "a.k + b.k"),
    "one handle twice": ("val a = shared D(c, 1)|val b = a", "a.k + b.k"),
    "handle and one": ("val a = shared D(c, 1)|val b = D(c, 2)", "a.k + b.k"),
    "var": ("var a = D(c, 1)", "a.k"),
    "vars": ("var a = D(c, 1)|var b = D(c, 2)", "a.k + b.k"),
    "var and val": ("var a = D(c, 1)|val b = D(c, 2)", "b.k + a.k"),
    "var, replaced before": ("var a = D(c, 1)|a = D(c, 2)|val b = D(c, 3)", "a.k + b.k"),
    "var of a handle": ("var a = shared D(c, 1)|val b = a|a = shared D(c, 3)", "a.k + b.k"),
    "var array": ("var a: [D; 2] = [D(c, 1), D(c, 2)]|a[0] = D(c, 4)", "a[0].k"),
    "closures": ("val a = adder(D(c, 1))|val b = adder(D(c, 2))", "a() + b()"),
    "closure and one": ("val x = D(c, 1)|val a = func() -> Int { return x.k }|val b = D(c, 2)", "a() + b.k"),
    "`copy` block that changes it": ("val a = V(c, 1)|val b = V(c, 2)", "a.k + b.k"),
    "`copy` block, array": ("val a: [V; 2] = [V(c, 1), V(c, 2)]", "a[0].k + a[1].k"),
    "`copy` block that others see": ("val a = G(c, 1)|val b = G(c, 2)", "a.k + b.k"),
    "`copy` block, a var too": ("val a = V(c, 1)|var b = V(c, 2)", "a.k + b.k"),
}
F = "func() -> Int { return %s }"
# %(d)s: the declarations; %(f)s: the closure.
USES = {
    "name": "%(d)s|val f = %(f)s|c.add(715 + f())",
    "two names": "%(d)s|val f = %(f)s|val g = f|c.add(715 + g() + f())",
    "two closures": "%(d)s|val f = %(f)s|val g = %(f)s|c.add(715 + g())",
    "not called": "%(d)s|val f = %(f)s|c.add(715)",
    "block": "%(d)s|if num(c, 1) > 0 { val f = %(f)s|c.add(f()) }|c.add(715)",
    "outlives its block": "var f = adder(D(c, 9))|if num(c, 1) > 0 { %(d)s|f = %(f)s|c.add(705) }|c.add(715 + f())",
    "list": "var fs: [func() -> Int] = []|if num(c, 1) > 0 { %(d)s|fs.push(%(f)s)|c.add(705) }|c.add(fs[0]())|fs.clear()|c.add(716)",
    "list of three": "%(d)s|val f = %(f)s|val fs = [f, f, %(f)s]|c.add(715 + fs[2]())",
    "loop over a list": "%(d)s|val fs = [%(f)s, %(f)s]|for g in fs { c.add(715 + g()) }|c.add(716)",
    "object": "%(d)s|val o = Fn(%(f)s)|c.add(715 + o.f())",
    "object, copied": "%(d)s|val o = Fn(%(f)s)|val p = o|c.add(715 + p.f())",
    "object that calls it last": "%(d)s|val o = Fe(%(f)s, c)|c.add(715)",
    "handle": "%(d)s|val o = shared Fn(%(f)s)|val p = o|c.add(715 + p.f())",
    "handle that outlives": "var o: shared Fn? = null|if num(c, 1) > 0 { %(d)s|o = shared Fn(%(f)s)|c.add(705) }|c.add(715)|o = null|c.add(716)",
    "array": "%(d)s|val fs: [func() -> Int; 2] = [%(f)s, %(f)s]|c.add(715 + fs[1]())",
    "tuple": "%(d)s|val t = (%(f)s, 3)|val (g, n) = t|c.add(715 + g() + n)",
    "map": "var m: Map[Int, func() -> Int] = Map()|if num(c, 1) > 0 { %(d)s|m.put(1, %(f)s)|c.add(705) }|c.add(m.get(1)())|m.clear()|c.add(716)",
    "enum": "%(d)s|val e = Ef.F(%(f)s)|match e {| Ef.F(g) -> { c.add(715 + g()) }| Ef.N -> { }|}|c.add(716)",
    "optional": "%(d)s|var o: Fn? = null|o = Fn(%(f)s)|if o != null { c.add(715 + o.f()) }|o = null|c.add(716)",
    "argument": "%(d)s|val n = run2(c, %(f)s)|c.add(715 + n)",
    "argument, a name": "%(d)s|val f = %(f)s|val n = run2(c, f) + num(c, 3)|c.add(715 + n)",
    "given back": "%(d)s|val g = same(%(f)s)|c.add(715 + g())",
    "given back, no name": "%(d)s|val n = same(%(f)s)() + num(c, 3)|c.add(715 + n)",
    "put by a callee": "var fs: [func() -> Int] = []|if num(c, 1) > 0 { %(d)s|put(fs, %(f)s)|c.add(705) }|c.add(fs[0]())",
    "replaced": "%(d)s|var f = %(f)s|f = adder(D(c, 9))|c.add(715 + f())",
    "captured": "%(d)s|val f = %(f)s|val g = func() -> Int { return f() + 1 }|c.add(715 + g())",
    "captured with one": "%(d)s|val f = %(f)s|val z = D(c, 9)|val g = func() -> Int { return f() + z.k }|c.add(715 + g())",
    "closure in a closure": "%(d)s|val g = func() -> Int { val f = %(f)s| return f() }|c.add(715 + g())|c.add(g())",
    "closure that a closure gives": "%(d)s|val g = func() -> func() -> Int { return %(f)s }|val f = g()|c.add(715 + f())",
    "task calls it": "%(d)s|val f = %(f)s|val h = spawn(\"t\") { return f() }|c.add(715 + await h)|c.add(716)",
    "task calls it in an object": "%(d)s|val o = shared Fn(%(f)s)|val h = spawn(\"t\") { return o.f() }|c.add(715 + await h)|c.add(716)",
    "task": "%(d)s|val h = spawn(\"t\") { return %(b)s }|c.add(715 + await h)|c.add(716)",
    "task that makes it": "%(d)s|val h = spawn(\"t\") { val f = %(f)s| return f() }|c.add(715 + await h)|c.add(716)",
    "deferred": "%(d)s|val f = %(f)s|defer c.add(715 + f())|c.add(716)",
}
# By the kind of capture, by the use, or `capture / use`.
LEFT = {
}
# What a closure that is only lent to a call borrows, beside what it ends.
LENT = {
    "a list": ("val z = [D(c, 4), D(c, 5)]", "z.len() + a.k"), "a list, second": ("val z = [D(c, 4), D(c, 5)]", "a.k + z.len()"),
    "an interface value": ("val z: Sh = S1(c, 4)", "z.id() + a.k"), "a map": ("var z: Map[Int, D] = Map()|z.put(1, D(c, 4))", "a.k + z.len()"),
}
# A lambda that `map` runs, or a task, writes a closure over a name that the next round of the
# loop gives another value.
ROUNDS = "|".join([
    "var fs: [func() -> Int] = []", "for k in range(3) { %s",
    "val x = [1].map(func(q: Int) -> func() -> Int { return func() -> Int { return q + %s } })", "fs.push(x[0])", "}",
    "c.add(fs[0]())", "c.add(fs[2]())", "fs.clear()", "c.add(716)"])
TASKS = "|".join([
    "val m: Mutex[func() -> Int] = Mutex(func() -> Int { return 0 })", "var fs: [func() -> Int] = []", "for k in range(3) { %s",
    "val h = spawn(\"t\") { m.lock().set(func() -> Int { return %s }) }", "await h", "fs.push(m.lock().get())", "}",
    "c.add(fs[0]())", "c.add(fs[2]())", "fs.clear()", "c.add(716)"])
NAMES = {
    "a number": ("val n = k * 5", "n"), "a var": ("var n = k * 5|n += 1", "n"), "the variable of the loop": ("val z = 1", "k"),
    "a String": ('val n = "a".repeat(k + 1)', "n.len()"), "an object": ("val n = C1(k)", "n.k"), "a handle": ("val n = shared C1(k)", "n.k"),
    "a value that ends": ("val n = D(c, k)", "n.k"), "a var that ends": ("var n = D(c, k)", "n.k"),
    "two that end": ("val n = D(c, k)|val o = D(c, k + 10)", "n.k + o.k"),
}
SHAPES = {"lent / " + name: "%s|val a = D(c, 1)|val n = run2(c, %s) + num(c, 3)|c.add(715 + n)" % (made, F % body) for name, (made, body) in LENT.items()}
SHAPES |= {"%s / %s" % (way, name): text % at for way, text in (("lambda in map, rounds", ROUNDS), ("lambda in a task, rounds", TASKS)) for name, at in NAMES.items()}
# The closure of an earlier round has the value from then, and the turn is left where that is read,
# unless it is a copy that ends with the closure.
SHAPES_LEFT = {k for k in SHAPES if not k.startswith("lent") and not k.endswith(("a value that ends", "two that end"))}

# A closure of a turn that captured what is there for longer than the turns: where `D` ends says
# whether they race.
OUTER = """func main() {
    val pages: [shared Log] = [shared Log(), shared Log()]
%s
    for i in range(2) parallel {
        val a = D(pages[%s], 1)
        val f = func() -> Int { return %s }
        val n = f()
    }
}
"""
OUTSIDE = {
    "a var": ("    var b = D(shared Log(), 2)", "a.k + b.k"),
    "a closure": ("    val g = adder(D(shared Log(), 2))", "a.k + g()"),
    "a var, first": ("    var b = D(shared Log(), 2)", "b.k + a.k"),
    "a handle": ("    val s = shared D(shared Log(), 2)", "a.k + s.k"),
    "a number": ("    val n2 = 4", "a.k + n2"),
}
GROUP = 60


def cells():
    for capture, (d, body) in CAPTURES.items():
        for use, text in USES.items():
            yield "%s / %s" % (capture, use), text % {"d": d, "f": F % body, "b": body}
    yield from SHAPES.items()


def outside(ironc, workdir):
    """What is wrong with the loops over what lies outside them."""
    for name, (made, body) in OUTSIDE.items():
        for race in (True, False):
            path = os.path.join(workdir, "outside.iron")
            with open(path, "w") as f:
                f.write(HEAD + OUTER % (made, "i / 4" if race else "i", body))
            r = turn_end_matrix.run([ironc, "check", "--no-cache", "--borrow-check=off", path])
            codes = set(re.findall(r"error\[(E\d+)\]", r.stdout + r.stderr))
            if codes != ({"E0379"} if race else set()):
                yield "%s, %s: %s" % (name, "a race" if race else "right", sorted(codes))


def is_left(name):
    return name in LEFT or name in SHAPES_LEFT or any(part in LEFT for part in name.split(" / "))


def main():
    ironc, workdir = os.path.abspath(sys.argv[1]), sys.argv[2]
    jobs = int(sys.argv[3][2:]) if len(sys.argv) > 3 else 1
    os.makedirs(workdir, exist_ok=True)
    every = list(cells())
    names = {text: name for name, text in every}
    groups = [every[k:k + GROUP] for k in range(0, len(every), GROUP)]

    def judge(k):
        here = groups[k]
        return turn_end_matrix.judge(ironc, workdir, "capture%d" % k, HEAD,
                                     [t for n, t in here if not is_left(n)], [t for n, t in here if is_left(n)])
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        bad = [b for x in pool.map(judge, range(len(groups))) for b in x] + list(outside(ironc, workdir))
    for b in bad:
        what, _, text = b.partition(": ")
        print("%s: %s" % (what, names.get(text, "") and names[text] + ": " + text or text))
    print("turn_capture_matrix %s: %d cells, %d left, %d wrong"
          % ("FAILED" if bad else "OK", len(every), sum(is_left(n) for n, _ in every), len(bad)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
