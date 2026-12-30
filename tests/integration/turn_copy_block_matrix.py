#!/usr/bin/env python3
"""The `copy` blocks that the turns of a parallel `for` run beside a lock (#3811).

A `copy` block that writes a global writes it where the copy is made. A lock
that is taken after that, or was let go before, orders nothing, and a build
without the checker has to refuse the loop (E0380).

Whether a spelling copies is not written down here, it is counted: each of
SPELLINGS is run in a loop of one thread first, and the number its `copy`
block printed says what is expected of it:

    it copies      E0380 with the checker off, on and strict, in every
                   place of BESIDE but `held`, where the lock is held and the
                   program is accepted with the checker off and prints its count
    it does not    accepted with the checker off, or in REFUSED

KNOWN: copies that a build without the checker still lets by, and where. A
cell of it that is refused fails the test: take it off the list. REFUSED:
correct programs that are refused, with the reason.

Usage: turn_copy_block_matrix.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

TURNS = 8

HEAD = """import atomic

val GATE = Mutex(0)
val COUNT = AtomicInt.new(0)
var hits = 0
object Cp {
    var k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
    readonly func same() -> Cp { return self }
}
object In {
    var c: Cp
    init(c: Cp) { self.c = c }
    readonly func give() -> Cp { return self.c }
}
object Pl {
    val c: Cp
}
enum E {
    A(Cp),
    B
}
func mkc() -> Cp { return Cp(1) }
func idc(x: Cp) -> Cp { return x }
func look(x: Cp) -> Int { return x.k }
func viaval(x: Cp) -> Int {
    val y = x
    return y.k
}
func ret2(x: Cp) -> Cp {
    val y = x
    return y
}
func lf() -> Cp {
    val h = In(Cp(1))
    return h.c
}
func rl() -> Cp {
    val h = Cp(1)
    return h
}
func rif(x: Cp, b: Bool) -> Cp {
    if b { return x }
    return Cp(3)
}
func vp(var x: Cp) -> Cp {
    x.k = 3
    return x
}
object Gd {
    val c: Cp
    val n: Int
}
interface Shape { readonly func side() -> Int }
object Square impl Shape {
    var k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
    readonly func side() -> Int { return self.k }
}
func shape() -> Shape { return Square(1) }
interface Mixed { readonly func side() -> Int }
object Loud impl Mixed {
    var k: Int
    init(k: Int) { self.k = k }
    copy { hits += 1 }
    readonly func side() -> Int { return self.k }
}
object Quiet impl Mixed {
    val k: Int
    readonly func side() -> Int { return self.k }
}
func mixed() -> Mixed { return Loud(1) }
func dup[T](x: T) -> T { return x.copy() }
"""

C = "val c = Cp(1)\n"

SPELLINGS = {
    "construct": C,
    "from_call": "val c = mkc()",
    "val_name": C + "val d = c",
    "var_name": C + "var d = c\nd.k = 2",
    "val_name_used": C + "val d = c\nval z = d.k + c.k",
    "assign_name": C + "var d = Cp(2)\nd = c",
    "field_val": "val h = In(Cp(1))\nval d = h.c",
    "elem_val": "val xs = [Cp(1)]\nval d = xs[0]",
    "push_name": C + "var xs: [Cp] = []\nxs.push(c)",
    "push_temp": "var xs: [Cp] = []\nxs.push(Cp(1))",
    "lit_name": C + "val xs = [c]",
    "pos_construct": C + "val p = Pl(c)",
    "init_construct": C + "val p = In(c)",
    "pos_temp": "val p = Pl(Cp(1))",
    "init_temp": "val p = In(Cp(1))",
    "tuple_name": C + "val t = (c, 1)",
    "enum_name": C + "val e = E.A(c)",
    "store_field": C + "val h = In(Cp(2))\nvar g = h\ng.c = c",
    "store_elem": C + "var xs = [Cp(3)]\nxs[0] = c",
    "arg_lent": C + "val z = look(c)",
    "ret_param": C + "val d = idc(c)",
    "ret_self": C + "val d = c.same()",
    "ret_field": "val h = In(Cp(1))\nval d = h.give()",
    "viaval": C + "val z = viaval(c)",
    "ret2": C + "val d = ret2(c)",
    "for_elem": "val xs = [Cp(1)]\nfor x in xs { val z = x.k }",
    "for_elem_val": "val xs = [Cp(1)]\nfor x in xs { val y = x }",
    "lambda_cap": C + "val f = func() -> Int { return c.k }\nval z = f()",
    "lambda_cap_uncalled": C + "val f = func() -> Int { return c.k }",
    "spawn_cap": C + 'val h = spawn("t") { return c.k }\nval z = await h',
    "match_bind": "val e = E.A(Cp(1))\nmatch e {\n    E.A(x) -> { val z = x.k }\n    E.B -> { }\n}",
    "match_val": "val e = E.A(Cp(1))\nmatch e {\n    E.A(x) -> { val y = x }\n    E.B -> { }\n}",
    "opt_val": "val o: Cp? = Cp(1)\nval p = o",
    "opt_narrow": "val o: Cp? = Cp(1)\nif o != null { val p = o }",
    "copy_name": C + "val d = c.copy()",
    "copy_call": "val d = mkc().copy()",
    "copy_ctor": "val d = Cp(1).copy()",
    "copy_field": "val h = In(Cp(1))\nval d = h.c.copy()",
    "copy_elem": "val xs = [Cp(1)]\nval d = xs[0].copy()",
    "copy_stmt": C + "c.copy()",
    "copy_ret_field": "val h = In(Cp(1))\nval d = h.give().copy()",
    "copy_arg": C + "val z = look(c.copy())",
    "copy_field_read": C + "val z = c.copy().k",
    "list_copy": "val xs = [Cp(1)]\nval ys = xs.copy()",
    "list_slice": "val xs = [Cp(1)]\nval ys = xs[0..1]",
    "in_copy": "val h = In(Cp(1))\nval d = h.copy()",
    "in_name": "val h = In(Cp(1))\nval d = h",
    "rc_name": "val h = shared Cp(1)\nval d = h",
    "rc_copy": "val h = shared Cp(1)\nval d = h.copy()",
    "map_get": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nval g = m.get(1)",
    "ret_local_field": "val d = lf()",
    "ret_local": "val d = rl()",
    "ret_if": C + "val d = rif(c, true)",
    "list_get": "val xs = [Cp(1)]\nval g = xs.get(0)",
    "insert": C + "var xs: [Cp] = []\nxs.insert(0, c)",
    "contains": C + "val z = c.k == c.k",
    "lambda_var": "var c = Cp(1)\nval f = func() -> Int { return c.k }\nval z = f()",
    "var_param": "var c = Cp(1)\nval d = vp(c)",
    "deconstruct": C + "val (p, q) = (c, 1)",
    "field_deep": "val h = Pl(Cp(1))\nval z = h.c.k",
    "fixed": C + "val a: [Cp; 2] = [c, c]\nval b = a",
    "last_elem": "val xs = [Cp(1)]\nval d = xs[xs.len() - 1]",
    "unused_var": C + "var d = c",
    "interp": C + 'val s = "{c.k}"',
    "view": "val xs = [Cp(1)]\nval v = xs.view()\nval z = v[0].k",
    "view_elem": "val xs = [Cp(1)]\nval v = xs.view()\nval z = v[0]",
    "view_slice": "val xs = [Cp(1)]\nval v = xs.view().slice(0, 1)\nval z = v[0].k",
    "rc_field": "val h = shared In(Cp(1))\nval d = h.c",
    "filter": "val xs = [Cp(1)]\nval ys = xs.filter(func(x: Cp) -> Bool { return x.k == 1 })",
    "pop": "var xs = [Cp(1)]\nval z = xs.pop()",
    "paren_copy": C + "val d = (c)",
    "iface_copy": "val s = shape()\nval d = s.copy()",
    "iface_copy_temp": "val d = shape().copy()",
    "iface_name": "val s = shape()\nval z = s.side()",
    "iface_mixed": "val s = mixed()\nval d = s.copy()",
    "generic": C + "val d = dup(c)",
    "map_copy": "var m: Map[Int, Cp] = Map()\nm.put(1, Cp(1))\nval n = m.copy()",
    "tuple_copy": "val t = (Cp(1), 2)\nval u = t.copy()",
    "enum_copy": "val e = E.A(Cp(1))\nval f = e.copy()",
    "field_of_new": "val d = In(Cp(1)).c",
    "field_of_new_by_fields": "val d = Pl(Cp(1)).c",
    "copy_field_of_new": "val d = Pl(Cp(1)).c.copy()",
    "elem_of_new": "val d = [Cp(1)][0]",
    "map_put": C + "var m: Map[Int, Cp] = Map()\nm.put(1, c)",
    "push_field": "val h = Pl(Cp(1))\nvar xs: [Cp] = []\nxs.push(h.c)",
    "store_new": "var h = Pl(Cp(1))\nvar g = Cp(2)\ng = Cp(3)",
    "lent_field": "val h = Pl(Cp(1))\nval z = look(h.c)",
    "shared_of": C + "val h = shared Pl(c)",
    "iface_of_name": "val q = Square(1)\nval s: Shape = q",
    "lambda_gives_back": C + "val f = func(x: Cp) -> Cp { return x }\nval d = f(c)",
}

# Where the lock is. `W` is the spelling.
BESIDE = {
    "after": "W\nval gate = GATE.lock()\ngate.set(1)",
    "let go": "GATE.lock().set(1)\nW",
    "atomic after": "W\nval count = COUNT.add(1)",
    "held": "val gate = GATE.lock()\nW",
}

ONLY_SOME = ("let go", "atomic after")
ALL = ("after", "let go", "atomic after")
KNOWN = {
    # #4044: the copy is made only when the value has the part.
    "for_elem_val": ONLY_SOME,
    "match_val": ONLY_SOME,
    "opt_val": ONLY_SOME,
    "opt_narrow": ONLY_SOME,
    "list_copy": ONLY_SOME,
    "list_slice": ONLY_SOME,
    "map_get": ONLY_SOME,
    "ret_if": ONLY_SOME,
    "list_get": ONLY_SOME,
    "iface_mixed": ONLY_SOME,
    "map_copy": ONLY_SOME,
    "enum_copy": ONLY_SOME,
    "match_bind": ALL,
    "filter": ALL,
    "lambda_gives_back": ALL,
}
REFUSED = {
    # #4044: the function that gives a new object is taken to copy it.
    "from_call": ("after",),
    "copy_call": ("after",),
    "ret_local": ("after",),
    "iface_copy_temp": ("after",),
    "iface_name": ("after",),
}


def program(body, parallel):
    text = "\n".join("        " + line for line in body.split("\n"))
    head = "for i in range(%d) %s{" % (TURNS, "parallel " if parallel else "")
    return HEAD + "func main() {\n    %s\n%s\n    }\n    println(\"{hits}\")\n}\n" % (head, text)


def call(args):
    p = subprocess.run(args, capture_output=True, text=True, timeout=300)
    return p.returncode, p.stdout + p.stderr


def run(ironc, path):
    code, text = call([ironc, "build", "--borrow-check=off", path, "-o", path + ".out"])
    if code:
        return None, text
    code, text = call([path + ".out"])
    return (text.strip() if code == 0 else None), text


def cell(ironc, tmp, i, name, spelling):
    path = os.path.join(tmp, "c%d.iron" % i)
    with open(path, "w") as f:
        f.write(program(spelling, False))
    count, text = run(ironc, path)
    if count is None or not count.isdigit():
        return ["%s: does not run alone: %s" % (name, text[:600])], 0, 0
    copies, bad = int(count) > 0, []
    if copies and int(count) % TURNS:
        bad.append("%s: %s copies in %d turns" % (name, count, TURNS))
    for where, body in BESIDE.items():
        what = "%s, %s" % (name, where)
        with open(path, "w") as f:
            f.write(program(body.replace("W", spelling), True))
        code, text = call([ironc, "check", "--borrow-check=off", path])
        codes = set(re.findall(r"error\[(E\d+)\]", text))
        if code and codes != {"E0380"}:
            bad.append("%s: %s" % (what, text[:600]))
        elif copies and where != "held":
            if where in KNOWN.get(name, ()):
                if code:
                    bad.append("%s: in KNOWN and refused: take it off" % what)
            elif not code:
                bad.append("%s: copies and is accepted" % what)
            for mode in ("on", "strict"):
                if call([ironc, "check", "--borrow-check=" + mode, path])[0] == 0:
                    bad.append("%s: accepted (%s)" % (what, mode))
        elif code:
            if where not in REFUSED.get(name, ()):
                bad.append("%s: a correct program is refused: %s" % (what, text[:600]))
        elif where in REFUSED.get(name, ()):
            bad.append("%s: in REFUSED and accepted: take it off" % what)
        elif where == "held":
            got, text = run(ironc, path)
            if got != count:
                bad.append("%s: printed %s, not %s" % (what, text[:200], count))
    return bad, int(copies), 1 - int(copies)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    bad, copying, other = [], 0, 0
    with tempfile.TemporaryDirectory() as tmp, concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for b, c, o in ex.map(lambda x: cell(ironc, tmp, x[0], *x[1]), enumerate(SPELLINGS.items())):
            bad += b
            copying += c
            other += o
    for b in bad:
        print(b)
    print("turn_copy_block_matrix %s: %d spellings that copy and %d that do not, %d places each, %d wrong"
          % ("FAILED" if bad else "OK", copying, other, len(BESIDE), len(bad)))
    # A table that lost its spellings must not pass.
    return 1 if bad or copying < 40 or other < 10 else 0


if __name__ == "__main__":
    sys.exit(main())
