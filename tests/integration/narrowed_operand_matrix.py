#!/usr/bin/env python3
"""An operand used in place as what a test found, and a later operand of the
same operation that ends the test (#2806, the rule of #2080 and #2219).

The matrix: narrowed places by ways of giving the place to an operation.

  places   a field of a `var` local, a field of self, a `var` parameter, a
           `var` local of the function, a field of a `val` local; each as an
           object that owns memory and as a number
  ways     a pointer parameter, an optional pointer parameter, a `var`
           parameter, a receiver, a pointer parameter of an init, of a
           function value and of a method, a part of the place by pointer and
           to a `var` parameter, the target of a field assignment, an
           element by pointer, read and stored and a slice (the later operand
           is the index), and by value

For every cell two programs:

  ender     the later operand sets the place to null. E0377 in the default
            mode, with --borrow-check=on and with --borrow-check=strict.
            Before #2806 the cells of the pointer parameters, of a number
            given to a `var` parameter and every cell of a `var` local were
            accepted without the checker, most of them in the three, and
            the callee read the bytes of no value (an element stored into a
            `var` local wrote into a freed list).
  harmless  the later operand cannot reach the place. Accepted in the three
            modes; the programs of one place are built as one and print what
            is expected.

Cells that are not E0377, each for a reason written at EXCEPT below.

Usage: narrowed_operand_matrix.py IRONC [--keep DIR] [--programs DIR]
       --programs writes one program per cell and stops (for comparing two
       compilers).
"""
import os
import shutil
import subprocess
import sys
import tempfile

MODES = [["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]]
NOTE = "name number 4 long enough for the heap"

PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    var subs: [String]
    var k: Int
    init(i: Int) {
        self.note = name(i)
        self.subs = [name(i + 1), name(i + 2)]
        self.k = i
    }
    func show(n: Int) { println(self.note) }
    func viap(q: *Holder, n: Int) { println(q.note) }
}
object Pair {
    var a: Int
    var b: Int
    init(p: *Holder, n: Int) {
        self.a = p.note.len()
        self.b = n
        println(p.note)
    }
}
func two(p: *Holder, n: Int) { println(p.note) }
func twoo(p: ?*Holder, n: Int) { if p != null { println(p.note) } }
func twov(p: Holder, n: Int) { println(p.note) }
func twovar(var p: Holder, n: Int) {
    p.k = p.k + n
    p.k = p.k - n
    println(p.note)
}
func ps(p: *String, n: Int) { println(p.upper().lower()) }
func bump(var k: Int, n: Int) {
    k = k + n
    k = k - n
    println("{k}")
}
func pint(p: *Int, n: Int) { println("{p}") }
func vint(var p: Int, n: Int) {
    p = p + 0
    println("{p}")
}
func vi(p: Int, n: Int) { println("{p}") }
func wipel(var o: Holder?) -> Int {
    o = null
    return 1
}
func wipei(var o: Int?) -> Int {
    o = null
    return 1
}
func three() -> Int { return 3 }
object OB {
    var opt: Holder?
    var n: Int?
    init() {
        self.opt = Holder(4)
        self.n = 7
    }
    func wipe() -> Int {
        self.opt = null
        self.n = null
        return 1
    }
%SELF%
}
'''

# way -> (statement, what a harmless run prints). X is the place, E the
# later operand.
OBJ_WAYS = {
    "pointer": ("two(X, E)", NOTE),
    "optional_pointer": ("twoo(X, E)", NOTE),
    "var_parameter": ("twovar(X, E)", NOTE),
    "receiver": ("X.show(E)", NOTE),
    "init_pointer": ("val pr = Pair(X, E)", NOTE),
    "function_value_pointer": ("fv(X, E)", NOTE),
    "method_pointer": ("hh.viap(X, E)", NOTE),
    "part_pointer": ("ps(X.note, E)", NOTE),
    "part_var_parameter": ("bump(X.k, E)", "4"),
    "field_assignment": ("X.k = E", None),
    "element_pointer": ("ps(X.subs[E % 2], 1)", "name number 6 long enough for the heap"),
    "element_read": ("println(X.subs[E % 2])", "name number 6 long enough for the heap"),
    "slice": ("println(\"{X.subs[E % 2..2].len()}\")", "1"),
    "element_store": ("X.subs[E % 2] = \"name number 6 long enough for the heap\"", None),
    "by_value": ("twov(X, E)", NOTE),
}
INT_WAYS = {
    "pointer": ("pint(X, E)", "7"),
    "var_parameter": ("vint(X, E)", "7"),
    "by_value": ("vi(X, E)", "7"),
}

# place -> (kind, X, where the statement goes, ender, harmless)
#   where: "main" (inside main, after SETUP), "self" (a method of OB),
#   "param" (a function with a `var` parameter).
PLACES = {
    "var_local_field": ("obj", "b.opt", "main", "var b = OB()", "b.wipe()", "3"),
    "self_field": ("obj", "self.opt", "self", "", "self.wipe()", "3"),
    "var_parameter": ("obj", "o", "param", "", "wipel(o)", "3"),
    "var_local": ("obj", "o", "main", "var o: Holder? = Holder(4)\n    var z: Holder? = Holder(5)",
                  "wipel(o)", "wipel(z)"),
    "val_local_field": ("obj", "b.opt", "main", "val b = OB()", None, "three()"),
    "var_local_field_number": ("int", "b.n", "main", "var b = OB()", "b.wipe()", "3"),
    "self_field_number": ("int", "self.n", "self", "", "self.wipe()", "3"),
    "var_parameter_number": ("int", "i", "param", "", "wipei(i)", "3"),
    "var_local_number": ("int", "i", "main", "var i: Int? = 7\n    var z: Int? = 8",
                         "wipei(i)", "wipei(z)"),
    "val_local_field_number": ("int", "b.n", "main", "val b = OB()", None, "three()"),
}

# EXCEPT: ender cells that are not E0377 in every mode.
#   "copied": a number is copied out where the operand is evaluated; the
#       program is accepted and prints the value the test found.
#   "rejected": the arguments of a method are read again against the
#       parameter types after the later one ended the test: E0217, a
#       rejection in every mode with another code.
#   "checker": a `var` local given by value. The unchecked build stops at run
#       time and the borrow checker gives its own E0377; the rule of every
#       build covers what is used in place.
def ender_expectation(place, way):
    kind, x, where = PLACES[place][0], PLACES[place][1], PLACES[place][2]
    if kind == "int" and way == "by_value":
        return "copied"
    if way == "method_pointer":
        return "rejected"
    if place == "var_local" and way == "by_value":
        return "checker"
    return "E0377"


# Cells that are not programs of the matrix: a `val` is not given to a
# `var` parameter, is no receiver of a method that changes it and is not
# assigned; a pointer into self or into a `var` parameter is not given to a
# function value (E0378 with the borrow checker on, whatever follows).
def cell_exists(place, way):
    where = PLACES[place][2]
    if place.startswith("val_") and way in ("var_parameter", "receiver", "part_var_parameter",
                                            "field_assignment", "element_store"):
        return False
    if way == "function_value_pointer" and where != "main":
        return False
    return True


# What the rule leaves to a copy: a `var` of the function read before the
# later operand and not used where it lives. Accepted without the checker
# (the borrow checker has its own E0377 for a value read before a later
# operand changes its variable); the program prints what the variable held.
COPIED = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func ws(var o: String?) -> Int {
    o = null
    return 1
}
func wipes(var o: String?) -> String {
    o = null
    return " and more"
}
func main() {
    var s: String? = name(1)
    if s != null { println(s[ws(s)]) }
    var t: String? = name(2)
    if t != null { println(t[ws(t)..4]) }
    var u: String? = name(3)
    if u != null { u += wipes(u) }
    if u != null { println(u) }
}
'''
COPIED_PRINTS = ["a", "ame", "name number 3 long enough for the heap and more"]


def program(place, stmts):
    kind, x, where, setup, _e, _h = PLACES[place]
    # One test for each statement: a call ends the test of a field path.
    test = "\n    ".join("if %s != null {\n        %s\n    }" % (x, s) for s in stmts)
    common = "val fv = two\n    var hh = Holder(1)"
    if where == "self":
        pre = PRE.replace("%SELF%", "    func go() {\n    %s\n    %s\n    }" % (common, test))
        return pre + "func main() {\n    var b = OB()\n    b.go()\n}\n"
    pre = PRE.replace("%SELF%", "")
    if where == "param":
        ty = "Holder?" if kind == "obj" else "Int?"
        init = "Holder(4)" if kind == "obj" else "7"
        return (pre + "func run(var %s: %s) {\n    %s\n    %s\n}\n" % (x, ty, common, test) +
                "func main() {\n    var w: %s = %s\n    run(w)\n}\n" % (ty, init))
    return pre + "func main() {\n    %s\n    %s\n    %s\n}\n" % (setup, common, test)


def codes(ironc, path, mode):
    p = subprocess.run([ironc, "check", path] + mode, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=120)
    out = p.stdout.decode("utf-8", "replace")
    found = sorted(set(w[6:11] for w in out.split() if w.startswith("error[E")))
    return p.returncode, found, out


def main():
    ironc = os.path.abspath(sys.argv[1])
    keep = sys.argv[sys.argv.index("--keep") + 1] if "--keep" in sys.argv else None
    programs = sys.argv[sys.argv.index("--programs") + 1] if "--programs" in sys.argv else None
    work = programs or keep or tempfile.mkdtemp(prefix="narrowed_operand_")
    os.makedirs(work, exist_ok=True)
    failures = []
    enders = harmless = 0
    try:
        for place, (kind, x, where, setup, ender, harm) in PLACES.items():
            ways = OBJ_WAYS if kind == "obj" else INT_WAYS
            kept, expected = [], []
            for way, (stmt, prints) in ways.items():
                if not cell_exists(place, way):
                    continue
                if ender is not None:
                    path = os.path.join(work, "ender_%s_%s.iron" % (place, way))
                    with open(path, "w") as f:
                        f.write(program(place, [stmt.replace("X", x).replace("E", ender)]))
                    if not programs:
                        want = ender_expectation(place, way)
                        for mode in MODES:
                            rc, found, out = codes(ironc, path, mode)
                            label = "%s/%s ender (%s)" % (place, way, " ".join(mode) or "default")
                            if want == "E0377" and (rc == 0 or found != ["E0377"]):
                                failures.append("%s: want E0377 alone, got rc=%d %s" % (label, rc, found))
                            elif want == "rejected" and rc == 0:
                                failures.append("%s: accepted" % label)
                            elif want == "copied" and rc != 0:
                                failures.append("%s: a copied number is rejected: %s" % (label, found))
                            elif want == "checker" and ((rc == 0) != ('--borrow-check=off' in mode)):
                                failures.append("%s: rc=%d %s" % (label, rc, found))
                        enders += 1
                if programs:
                    path = os.path.join(work, "harmless_%s_%s.iron" % (place, way))
                    with open(path, "w") as f:
                        f.write(program(place, [stmt.replace("X", x).replace("E", harm)]))
                kept.append(stmt.replace("X", x).replace("E", harm).replace("val pr", "val pr%d" % len(kept)))
                if prints is not None:
                    expected.append(prints)
                harmless += 1
            if programs:
                continue
            path = os.path.join(work, "harmless_%s.iron" % place)
            with open(path, "w") as f:
                f.write(program(place, kept))
            ok = True
            for mode in MODES:
                rc, found, out = codes(ironc, path, mode)
                if rc != 0:
                    failures.append("%s harmless (%s): rejected %s\n%s" %
                                    (place, " ".join(mode) or "default", found, out))
                    ok = False
            if not ok:
                continue
            exe = os.path.join(work, "harmless_%s.bin" % place)
            b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=600, cwd=work)
            if b.returncode != 0:
                failures.append("%s harmless: does not build\n%s" % (place, b.stdout.decode("utf-8", "replace")))
                continue
            r = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
            got = r.stdout.decode("utf-8", "replace").splitlines()
            if r.returncode != 0 or got != expected:
                failures.append("%s harmless: exit %d, printed %s, expected %s" %
                                (place, r.returncode, got, expected))
        path = os.path.join(work, "copied_local.iron")
        with open(path, "w") as f:
            f.write(COPIED)
        if not programs:
            rc, found, out = codes(ironc, path, ["--borrow-check=off"])
            if rc != 0:
                failures.append("copied_local: rejected without the checker %s\n%s" % (found, out))
            else:
                exe = os.path.join(work, "copied_local.bin")
                b = subprocess.run([ironc, "build", "--borrow-check=off", path, "-o", exe], stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, timeout=600, cwd=work)
                r = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   timeout=60) if b.returncode == 0 else None
                got = r.stdout.decode("utf-8", "replace").splitlines() if r else None
                if r is None or r.returncode != 0 or got != COPIED_PRINTS:
                    failures.append("copied_local: printed %s, expected %s" % (got, COPIED_PRINTS))
    finally:
        if not keep and not programs:
            shutil.rmtree(work, ignore_errors=True)
    if programs:
        print("programs written to %s" % work)
        return 0
    if failures:
        for f in failures:
            print("FAIL: " + f)
        return 1
    print("narrowed_operand_matrix OK (%d ender cells in three modes, %d harmless cells in %d programs)"
          % (enders, harmless, len(PLACES)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
