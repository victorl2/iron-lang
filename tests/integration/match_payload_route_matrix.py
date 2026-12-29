#!/usr/bin/env python3
"""The matrix of #3019: a view of the payload of a `match`, by the route it is read.

An arm of a `match` reads a payload that owns a list where the subject
keeps it. Once the subject is changed no view of the payload may be read
(E0377, "A match arm that views its subject" in docs/dev/BORROW-CHECK.md),
whatever name the view has or has not.

What is matched (SUBJECTS):
    local     a `var` of the function, changed by a function that is given it
              for a `var` parameter, or by a lambda
    global    a global, changed by a function that names it
    element   an element of a global list, which a function replaces
    iface     a local of interface type (a type match)
    looped    an element of a local list, in a `for` over the same list: a
              function that is given the list assigns the element (#2652)

How the view is made or carried (CARRIES):
    name, view, slice, part      in the arm: the payload itself, `q.view()`,
              `q.view().slice(0, 2)`, the result of a function given it (#2988)
    kept, keptslice, keptpart    a variable of the function that the arm gives
              `q.view()`, read after the arm: itself, a slice, a function's
              result (#3013)
    given     the variable is given to a function for a `var` view parameter
    carried   the variable is given the view by a later round of a loop, from
              a second variable
    again     the variable is read when the match is entered another time,
              after a round that changed the subject

Where it is read (READS):
    after     bound to a `val`, read after the change
    lent      given to a function beside the one that makes the change
    loop      a `for` loop over it whose body makes the change
    lambda    by a lambda given beside the function that makes the change (#2602)
    operand   in an operand of a String, before one that makes the change

Every cell is one program, written twice: the change of the subject
(`break`) and of another value of its type (`near`). `ahead` is a third
form of two of the reads: the subject is changed, after the last read
(`after`: the change comes before the match; `lambda`: the callee runs the
lambda that reads first).

  break   an error (E0377, or E0370 of the view rule) without the checker,
          with --borrow-check=on and with strict. In an arm on an element of
          a list the unchecked mode leaves the program to the pin of the
          list, which stops it: E0377 with the checker.
  near, ahead   accepted in the three modes.

A part of the cells is built without the checker (a break also without the
errors of every build: --no-borrow-check) and run under
valgrind: a near miss runs clean; of the breaks that were accepted by a
unchecked build before the rule (FREED), each reads freed memory, or stops
where a view held over a call of a function value is pinned (#2963) before it
does: the error stands for a real failure. Those whose arm holds the subject
(HELD, #3429) run clean. No near miss may stop (#3139).

Usage: match_payload_route_matrix.py IRONC [--full] [--only SUBSTRING] [--write DIR]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

SUBJECTS = ["local", "global", "element", "iface", "looped"]
CARRIES = ["name", "view", "slice", "part", "kept", "keptslice", "keptpart", "given", "carried", "again"]
READS = ["after", "lent", "loop", "lambda", "operand"]
IN_ARM = {"name", "view", "slice", "part"}
MODES = [["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]]

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
enum Msg { Items([String]), Empty }
interface Thing { func id() -> Int }
object TI impl Thing {
    val w: [String]
    func id() -> Int { return 1 }
}
object TJ impl Thing {
    val k: Int
    func id() -> Int { return 2 }
}
var ys: [String] = [name(3), name(4)]
var g1: Msg = Msg.Items([name(5), name(6)])
var g2: Msg = Msg.Items([name(5), name(6)])
var l1: [Msg] = [Msg.Items([name(5), name(6)])]
var l2: [Msg] = [Msg.Items([name(5), name(6)])]
func fresh() -> Msg { return Msg.Items([name(7), name(8)]) }
func setg1() { g1 = fresh() }
func setg2() { g2 = fresh() }
func setl1() { l1 = [fresh()] }
func setl2() { l2 = [fresh()] }
func setm(var m: Msg) { m = fresh() }
func sett(var t: Thing) { t = TI([name(7), name(8)]) }
func sete(var ms: [Msg]) { ms[0] = fresh() }
func one(f: func() -> Void) -> Int {
    f()
    return 1
}
func use(v: View[String], f: func() -> Void) {
    f()
    println(v[0])
}
func second(a: func() -> Void, b: func() -> Void) {
    b()
    a()
}
func first(a: func() -> Void, b: func() -> Void) {
    a()
    b()
}
func put(q: View[String], var k: View[String]) { k = q }
func part(q: View[String]) -> View[String] { return q.slice(0, 2) }
'''


def cells():
    for s in SUBJECTS:
        for c in CARRIES:
            for r in READS:
                if c == "again" and r != "after":
                    continue        # one read, at the head of the arm
                if s in ("looped", "iface") and c not in IN_ARM:
                    # Of `looped` the loop is what is looked at; past it the
                    # subject is `element`. A view of the binding of a type
                    # match may not leave the arm: E0369 on every build.
                    continue
                for form in ("break", "near", "ahead"):
                    if form == "ahead" and (r not in ("after", "lambda") or c == "again"):
                        continue
                    yield s, c, r, form


def change(s, own):
    """(a statement, a function value) that change the subject, or another value."""
    k = "1" if own else "2"
    if s == "global":
        return "setg%s()" % k, "setg" + k
    if s == "element":
        return "setl%s()" % k, "setl" + k
    if s == "iface":
        return "sett(t%s)" % k, "func() { t%s = TJ(1) }" % k
    if s == "looped":
        return "sete(a%s)" % k, "func() { a%s[0] = Msg.Empty }" % k
    return "setm(m%s)" % k, "func() { m%s = Msg.Empty }" % k


def read(r, e, form, stmt, fn):
    if form == "ahead":
        if r == "after":
            return ["val v = " + e, "println(v[0])"]
        return ["first(func() { println(%s[0]) }, %s)" % (e, fn)]
    if r == "after":
        return ["val v = " + e, stmt, "println(v[0])"]
    if r == "lent":
        return ["use(%s, %s)" % (e, fn)]
    if r == "loop":
        return ["for s in %s {" % e, "    " + stmt, "    println(s)", "}"]
    if r == "lambda":
        return ["second(func() { println(%s[0]) }, %s)" % (e, fn)]
    return ['println("{%s[0]} {one(%s)}")' % (e, fn)]


def program(cell):
    s, c, r, form = cell
    stmt, fn = change(s, form != "near")
    payload = "q.w" if s == "iface" else "q"
    subject = {"local": "m1", "global": "g1", "element": "l1[0]", "iface": "t1", "looped": "a1[0]"}[s]
    out = {"local": ["var m1 = Msg.Items([name(5), name(6)])", "var m2 = Msg.Items([name(5), name(6)])"],
           "iface": ["var t1: Thing = TI([name(5), name(6)])", "var t2: Thing = TI([name(5), name(6)])"],
           "looped": ["var a1 = [Msg.Items([name(5), name(6)])]", "var a2 = [Msg.Items([name(5), name(6)])]"],
           }.get(s, [])

    def match(body):
        pattern = "TI(q)" if s == "iface" else "Msg.Items(q)"
        return (["match %s {" % subject, "    %s -> {" % pattern] + ["        " + b for b in body] +
                ["    }", "    else -> { println(\"none\") }", "}"])

    def loop(body):
        return ["for i in range(2) {"] + ["    " + b for b in body] + ["}"]

    if form == "ahead" and r == "after":
        out.append(stmt)
    if c in IN_ARM:
        e = {"name": payload, "view": payload + ".view()", "slice": payload + ".view().slice(0, 2)",
             "part": "part(%s)" % payload}[c]
        if c == "name" and r == "after":
            body = [b for b in read(r, e, form, stmt, fn) if not b.startswith("val v")]
            body = [b.replace("v[0]", e + "[0]") for b in body]
        else:
            body = read(r, e, form, stmt, fn)
        lines = match(body)
        if s == "looped":
            lines = ["for x in a1 {"] + ["    " + b for b in lines] + ["}"]
        out += lines
    else:
        assign = "put(%s, keep)" % payload if c == "given" else "keep = %s.view()" % payload
        if c == "carried":
            out += ["var later = ys.view()", "var keep = ys.view()"]
            out += loop(["keep = later"] + match(["later = %s.view()" % payload]))
        elif c == "again":
            out += ["var keep = ys.view()"]
            out += loop(match(["if i == 1 { println(keep[0]) }", assign]) + [stmt])
        else:
            out += ["var keep = ys.view()"] + match([assign])
        if c != "again":
            e = {"keptslice": "keep.slice(0, 2)", "keptpart": "part(keep)"}.get(c, "keep")
            out += read(r, e, form, stmt, fn)
    return HEAD + "func main() {\n" + "".join("    " + l + "\n" for l in out) + "}\n"


def pinned(cell):
    """In the arm, the list the subject lies in is replaced: the pin stops a build without the checker,
    whether or not the payload is read afterwards."""
    s, c, r, form = cell
    return s == "element" and c in IN_ARM and (form == "break" or (form, r) == ("ahead", "lambda"))


def expected(cell):
    s, _, r, form = cell
    if pinned(cell) or (s, r, form) == ("looped", "lambda", "ahead"):
        # (`looped`: an element of the list a `for` is over is replaced in
        # its body, the rule of the loop, with the checker only.)
        return ["accept", "reject", "reject"]
    return ["reject" if form == "break" else "accept"] * 3


def held(cell):
    """Without the rule the payload lives until the arm ends: it runs clean."""
    return cell[3] == "break" and cell[:3] in HELD


def freed(cell):
    """A build without the checker of main before #3019 accepted it and read freed memory."""
    s, c, r, form = cell
    return form == "break" and (c, r) in FREED.get(s, ())


VIEW_PIN_STOP = "value changed while a view of it is in use"


def stopped_by_view_pin(rc, out):
    """The change stopped the program, and nothing freed was read before."""
    return rc != 0 and VIEW_PIN_STOP in out and "Invalid" not in out


PAST = {(c, r) for c in ("kept", "keptslice", "keptpart", "given", "carried") for r in READS}
FREED = {
    "local": {(c, r) for c, r in PAST if r == "lambda"},
    "global": {(c, r) for c, r in PAST if r == "lambda" or
               (c in ("keptslice", "keptpart", "carried") and r in ("lent", "loop"))} |
              {("carried", "after"), ("again", "after")},
    "element": {(c, r) for c, r in PAST if r != "operand"} | {("again", "after")},
}
# Read freed memory too, until the arm held a subject it may replace (#3429).
HELD = {("iface", "part", "loop"), ("looped", "name", "after")}


def run(cmd, timeout=120, **kw):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, **kw)
        return p.returncode, p.stdout.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return 124, "time limit"


def is_run(cell, full):
    s, c, r, form = cell
    if s == "iface" and r == "lambda":
        return False    # does not compile: #1930
    if full or freed(cell) or pinned(cell) or held(cell):
        return True
    return form != "break" and (len(s) + 3 * CARRIES.index(c) + READS.index(r)) % 4 == 0


def observe(ironc, work, cell, full, valgrind):
    label = "_".join(cell)
    path = os.path.join(work, label + ".iron")
    with open(path, "w") as f:
        f.write(program(cell))
    for mode, want in zip(MODES, expected(cell)):
        rc, out = run([ironc, "check", path] + mode)
        codes = set(re.findall(r"^error\[(E\d+)\]", out, re.M))
        ok = rc == 0 if want == "accept" else bool(codes) and codes <= {"E0377", "E0370"}
        if not ok:
            return "%s: %s expected in mode %s, got %s\n%s" % (label, want, mode or "default", sorted(codes) or rc, out[:900])
    if not valgrind or not is_run(cell, full):
        return None
    exe = os.path.join(work, label + ".bin")
    rc, out = run([ironc, "build", path, "-o", exe] + ["--no-borrow-check" if cell[3] == "break" else "--borrow-check=off"], cwd=work)
    if rc != 0:
        return "%s: does not build\n%s" % (label, out[:900])
    rc, out = run(["valgrind", "-q", "--error-exitcode=99", exe], cwd=work)
    os.unlink(exe)
    if pinned(cell):
        # (The pin is let go of where the payload is read for the last time.)
        if cell[3] == "ahead" and rc == 0:
            return None
        if rc == 0 or "list changed while a pointer to one of its elements is in use" not in out or "Invalid" in out:
            return "%s: not stopped by the pin (exit %d)\n%s" % (label, rc, out[:900])
    elif cell[3] != "break" or held(cell):
        if rc != 0:
            return "%s: does not run clean (exit %d)\n%s" % (label, rc, out[:900])
    elif freed(cell) and "Invalid read" not in out and not stopped_by_view_pin(rc, out):
        return "%s: no read of freed memory without the rule (exit %d)\n%s" % (label, rc, out[:900])
    return None


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    full = "--full" in sys.argv
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    todo = [c for c in cells() if only in "_".join(c)]
    if "--write" in sys.argv:
        to = sys.argv[sys.argv.index("--write") + 1]
        os.makedirs(to, exist_ok=True)
        for c in todo:
            with open(os.path.join(to, "_".join(c) + ".iron"), "w") as f:
                f.write(program(c))
        return 0
    valgrind = shutil.which("valgrind") is not None
    with tempfile.TemporaryDirectory() as work:
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            failures = [r for r in pool.map(lambda c: observe(ironc, work, c, full, valgrind), todo) if r]
    for f in failures:
        print("FAIL: " + f)
    if failures or not todo:
        print("%d of %d cells failed" % (len(failures), len(todo)))
        return 1
    breaks = [c for c in todo if c[3] == "break"]
    ran = sum(1 for c in todo if valgrind and is_run(c, full))
    print("match_payload_route_matrix OK (%d programs: %d breaks rejected, %d of them stopped by the pin in a "
          "unchecked build, %d near misses accepted; %d run under valgrind)"
          % (len(todo), len(breaks), sum(map(pinned, breaks)), len(todo) - len(breaks), ran))
    return 0


if __name__ == "__main__":
    sys.exit(main())
