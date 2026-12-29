#!/usr/bin/env python3
"""The matrix of #2436: a writable view given to a function, by how the view
is held and by what it is given to, while a view of a part of an element is
in use.

A `ViewMut` given for a `ViewMut` parameter is a write of an element,
whatever the function does: read from the call and the signature alone, as
a list given to a `var` parameter is a change of the list (manual 2.3.1).

Rows, how the writable view is held: ROWS below. Columns, what it is given
to: COLUMNS below. Three views of a part: a view of a list of the element,
the bytes of a String of the element, and a view of a list of the element
that a function returns when it is given a view of the whole list (the
caller holds it as a view of something under the list).

A row and a view are two programs with one function per cell:

    break   the view of the part is taken, the writable view is given, the
            view of the part is read: E0370 on the marked line and no other
            error, without the checker, with --borrow-check=on and with
            strict.
    near    three functions per cell, accepted in the three modes, and the
            program runs without a memory error or a leak:
            before  the view of the part is read before the call only;
            lent    the writable view is given to the twin of the column
                    that takes a read-only `View`, and the view of the part
                    is read afterwards;
            whole   the view read afterwards is a view of the whole list.

E0370 is an error of every build, so a `break` cell cannot be built to show
what it did before: `--emit DIR` writes each break cell as a program of its
own, to be built by a compiler without the rule (the cells whose function
writes read freed memory there).

Usage: view_given_matrix.py IRONC [--keep DIR] [--emit DIR]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

HEAD = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func flag() -> Bool { return true }
object In {
    var label: String
    var items: [String]
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.items = [name(i + 200)]
        self.n = i
    }
}
object Holder {
    var rows: [In]
    init() { self.rows = [In(1), In(2)] }
}
var gxs: [In] = [In(1), In(2)]
func items_of(w: View[In]) -> View[String] { return w[0].items.view() }
func put(w: ViewMut[In]) { w[0] = In(7) }
func look(w: View[In]) -> Int { return w[0].n + w.len() }
func gput[T](w: ViewMut[T], make: func() -> T) { w[0] = make() }
func glook[T](w: View[T]) -> Int { return w.len() }
func pass(w: ViewMut[In]) -> ViewMut[In] { return w.slice(0, 2) }
func passr(w: View[In]) -> View[In] { return w.slice(0, 2) }
func apply(f: func(ViewMut[In]) -> Void, w: ViewMut[In]) { f(w) }
func applyr(f: func(View[In]) -> Int, w: View[In]) -> Int { return f(w) }
func repl(w: ViewMut[In]) -> Int {
    w[0] = In(7)
    return 1
}
func show_items(v: View[String], k: Int) { println("{v[0]} {k}") }
func show_bytes(v: View[UInt8], k: Int) { println("{v[0]} {k}") }
object Tool {
    val k: Int
    func put(w: ViewMut[In]) { w[0] = In(self.k) }
    func look(w: View[In]) -> Int { return w[0].n + self.k }
}
interface Putter {
    func put(w: ViewMut[In])
    func look(w: View[In]) -> Int
}
object Plain impl Putter {
    val k: Int
    func put(w: ViewMut[In]) { w[0] = In(self.k) }
    func look(w: View[In]) -> Int { return w[0].n + self.k }
}
object Made {
    val n: Int
    init(w: ViewMut[In]) {
        w[0] = In(7)
        self.n = w.len()
    }
}
object Seen {
    val n: Int
    init(w: View[In]) { self.n = w[0].n + w.len() }
}
object Keeper {
    val f: func(ViewMut[In]) -> Void
    val g: func(View[In]) -> Int
}
"""

# (The read-only twins of `generic` and `init` write `glook[In](V)` and
# `Seen(V.as_view())`: a `ViewMut` is not lent as a `View` there, #2842.)
# What the view is given to: (statements before the view of the part is
# taken, the call that is given the view V, the call of the read-only twin).
COLUMNS = {
    "func": ([], "put(V)", 'println("{look(V)}")'),
    "generic": ([], "gput(V, func() -> In { return In(7) })", 'println("{glook[In](V)}")'),
    "lambda": (["val lam = func(w: ViewMut[In]) { w[0] = In(7) }",
                "val lamr = func(w: View[In]) -> Int { return w[0].n }"],
               "lam(V)", 'println("{lamr(V)}")'),
    "value": (["val fv = put", "val fr = look"], "fv(V)", 'println("{fr(V)}")'),
    "through": ([], "apply(put, V)", 'println("{applyr(look, V)}")'),
    "in_list": (["val fs = [put]", "val frs = [look]"], "fs[0](V)", 'println("{frs[0](V)}")'),
    "in_field": (["val keeper = Keeper(put, look)"], "keeper.f(V)", 'println("{keeper.g(V)}")'),
    "method": (["var tool = Tool(7)"], "tool.put(V)", 'println("{tool.look(V)}")'),
    "interface": (["var plain: Putter = Plain(7)"], "plain.put(V)", 'println("{plain.look(V)}")'),
    "init": ([], 'println("{Made(V).n}")', 'println("{Seen(V.as_view()).n}")'),
    # the function gives a view back and a number is written through it
    "returns": ([], "pass(V)[0].n = 5", 'println("{passr(V)[0].n}")'),
    "nested": ([], "put(pass(V))", 'println("{look(passr(V))}")'),
    # the view of the part is an operand of the call a later operand of
    # which is given the writable view
    "operand": ([], "show_PART(TAKE, repl(V))", "show_PART(TAKE, look(V))"),
    # the read is deferred and the call comes after it (`before`: the call
    # is deferred and the read comes first)
    "deferred": ([], "put(V)", 'println("{look(V)}")'),
}
NO_LENT = {}

# How the writable view is held: (statements, V, the place the view of the
# part is taken through).
ROWS = {
    "val": (["var xs = [In(1), In(2)]", "val m = xs.view_mut()"], "m", "xs"),
    "var": (["var xs = [In(1), In(2)]", "var m = xs.view_mut()"], "m", "xs"),
    "statement": (["var xs = [In(1), In(2)]"], "xs.view_mut()", "xs"),
    "slice": (["var xs = [In(1), In(2)]", "val m = xs.view_mut()"], "m.slice(0, 2)", "xs"),
    "through": (["var xs = [In(1), In(2)]", "val m = xs.view_mut()"], "m", "m"),
    "parameter": ([], "m", "m"),
    "global": (["gxs = [In(1), In(2)]"], "gxs.view_mut()", "gxs"),
    "field": (["var h = Holder()"], "h.rows.view_mut()", "h.rows"),
    "either": (["var xs = [In(1), In(2)]", "var ys = [In(3), In(4)]", "var m = ys.view_mut()",
                "if flag() {", "    m = xs.view_mut()", "}"], "m", "xs"),
    # the writable view is of a list inside an element, taken through a
    # view of the list around it
    "inner": (["var hs = [Holder(), Holder()]", "var hm = hs.view_mut()"],
              "hm[0].rows.view_mut()", "hs[0].rows"),
    "inner_var": (["var hs = [Holder(), Holder()]", "var hm = hs.view_mut()",
                   "hm = hm.slice(0, 2)"], "hm[1].rows.view_mut()", "hs[1].rows"),
}
PARTS = {"items": ("P[0].items.view()", "println(v[0])"),
         "bytes": ("P[0].label.bytes()", 'println("{v[0]}")'),
         "helper": ("items_of(W)", "println(v[0])")}
# Near misses that are accepted by a build without the checker and not with the checker
# on: (row, column, kind) -> the reason, "" is any. Checked in the default
# mode like the others and left out of the checked modes and of the program
# that is run.
HELD = {}
# Near misses that are rejected on every build: E0377, what a function value
# read out of storage changes is not known, so under a view of a global it
# may change the global, and a view of a global that code which is called
# may change is an error of every build (#2840). Left out of the program of
# every mode, and each is checked to be rejected with E0377 alone in the
# unchecked mode.
EVERY = {}
for _column in ("in_list", "in_field"):
    EVERY[("global", _column)] = "a function value read out of storage, over a global"
# E0377 (#2725): a function value read out of a field is taken to write
# through a writable view it is given, also when the type of the field
# declares a read-only `View` (#2841)
HELD[("", "in_field", "lent")] = "#2841"


def held(row, column, kind):
    for key in ((row, column, kind), ("", column, kind), (row, "", kind), (row, column, "")):
        if key in HELD:
            return HELD[key]
    return None


def every(row, column):
    return EVERY.get((row, column))


def kinds_of(column, group):
    if group == "break":
        return ["break"]
    kinds = ["before", "lent", "whole"]
    if column in NO_LENT:
        kinds.remove("lent")
    if column == "operand":
        kinds.remove("before")   # the view is not read before the call it is an operand of
    return kinds


def cell(row, part, column, kind):
    setup, view, place = ROWS[row]
    before, give, lent = COLUMNS[column]
    take, read = PARTS[part]
    whole = f"{place}.as_view()" if place == "m" else f"{place}.view()"
    taken = take.replace("P", place).replace("W", whole)
    if kind == "whole":
        taken = whole
        read = 'println("{v[0].n} {v.len()}")'
    call = (lent if kind == "lent" else give).replace("V", view)
    if column == "operand":
        if kind == "whole":
            call = 'println("{look(' + taken + ")} {repl(" + view + ')}")'
        else:
            call = call.replace("PART", "bytes" if part == "bytes" else "items").replace("TAKE", taken)
        body = [call + (" // E0370" if kind == "break" else "")]
    else:
        if kind == "break":
            call += " // E0370"
        body = [f"val v = {taken}"]
        if column == "deferred":
            body += (["defer " + call, read] if kind == "before" else ["defer " + read, call])
        else:
            body += [read, call] if kind == "before" else [call, read]
    lines = "\n".join("    " + x for x in setup + before + body)
    fn = f"{kind}_{column}"
    if row == "parameter":
        return (f"func {fn}(m: ViewMut[In]) {{\n{lines}\n}}\n",
                f"    var a_{fn} = [In(1), In(2)]\n    {fn}(a_{fn}.view_mut())\n")
    return f"func {fn}() {{\n{lines}\n}}\n", f"    {fn}()\n"


def program(row, part, group, runs=False, only=None):
    funcs, calls = "", ""
    for column in COLUMNS:
        if only and column != only:
            continue
        if group == "near" and not only and every(row, column):
            continue
        for kind in kinds_of(column, group):
            if runs and held(row, column, kind):
                continue
            f, c = cell(row, part, column, kind)
            funcs += f
            calls += c
    return HEAD + funcs + f"func main() {{\n{calls}}}\n"


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def check_program(ironc, work, row, part, group):
    """The failures of one program."""
    text = program(row, part, group)
    stem = f"{row}_{part}_{group}"
    path = os.path.join(work, stem + ".iron")
    with open(path, "w") as f:
        f.write(text)
    lines = text.split("\n")
    want = [("E0370", i) for i, l in enumerate(lines, 1) if l.endswith("// E0370")]
    if group == "break" and len(want) != len(COLUMNS):
        return [f"{stem}: {len(want)} marked lines for {len(COLUMNS)} columns"]
    failures = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        if '--borrow-check=off' not in mode and group == "near":
            # the programs of the checked modes leave out what an issue holds
            with open(path, "w") as f:
                f.write(program(row, part, group, runs=True))
        rc, out = run([ironc, "check", path] + mode, work)
        got = [(c, int(n)) for c, n in
               re.findall(r"error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out)]
        shown = " ".join(mode) or "default"
        for code, n in sorted(set(want) - set(got), key=lambda x: x[1]):
            failures.append(f"{stem} ({shown}): no {code} for `{lines[n - 1].strip()}`")
        if ('--borrow-check=off' not in mode or row == "global") and want:
            # With the checker, the structural rule says the same of the
            # lambda that writes through its parameter, at the write (#2427);
            # under a view of a global on every build (#2840).
            got = [(c, n) for c, n in got
                   if not (c == "E0377" and "val lam = func(w: ViewMut[In])" in lines[n - 1])]
        for code, n in sorted(set(got) - set(want), key=lambda x: x[1]):
            failures.append(f"{stem} ({shown}): unexpected {code} at line {n}\n{out[:1500]}")
        if rc != (1 if want else 0):
            failures.append(f"{stem} ({shown}): exit {rc}\n{out[:1500]}")
    if group == "near":
        for column in COLUMNS:
            if not every(row, column):
                continue
            one = os.path.join(work, f"{stem}_{column}.iron")
            with open(one, "w") as f:
                f.write(program(row, part, group, only=column))
            rc, out = run([ironc, "check", "--borrow-check=off", one], work)
            codes = set(re.findall(r"error\[(E\d+)\]", out))
            if rc != 1 or codes != {"E0377"}:
                failures.append(f"{stem}_{column} (default): not rejected with E0377 alone "
                                f"(exit {rc})\n{out[:1500]}")
    if want or failures:
        return failures
    rc, out = run([ironc, "build", "--borrow-check=off", path, "-o", stem + ".bin"], work)
    if rc != 0:
        return [f"{stem}: does not build\n{out[:1500]}"]
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                   "--errors-for-leak-kinds=definite,indirect",
                   os.path.join(work, stem + ".bin")], work)
    if rc != 0:
        return [f"{stem}: a near miss that is wrong at run time (exit {rc})\n{out[-2000:]}"]
    return []


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    if "--emit" in sys.argv:
        out = os.path.abspath(sys.argv[sys.argv.index("--emit") + 1])
        os.makedirs(out, exist_ok=True)
        for row in ROWS:
            for part in PARTS:
                for column in COLUMNS:
                    with open(os.path.join(out, f"{row}_{part}_{column}.iron"), "w") as f:
                        f.write(program(row, part, "break", only=column))
        return 0
    if not shutil.which("valgrind"):
        print("view_given_matrix SKIPPED (no valgrind)")
        return 0
    ironc = os.path.abspath(sys.argv[1])
    failures = []
    jobs = [(r, p, g) for r in ROWS for p in PARTS for g in ("break", "near")]
    with tempfile.TemporaryDirectory() as temporary:
        work = temporary
        if "--keep" in sys.argv:
            work = os.path.abspath(sys.argv[sys.argv.index("--keep") + 1])
            os.makedirs(work, exist_ok=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for found in pool.map(lambda j: check_program(ironc, work, *j), jobs):
                failures += found
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    tables = len(ROWS) * len(PARTS)
    breaks = tables * len(COLUMNS)
    near = tables * sum(len(kinds_of(c, "near")) for c in COLUMNS)
    waiting = len(PARTS) * sum(1 for r in ROWS for c in COLUMNS for k in kinds_of(c, "near")
                               if held(r, c, k) and not every(r, c))
    rejected = len(PARTS) * sum(len(kinds_of(c, "near")) for r in ROWS for c in COLUMNS
                                if every(r, c))
    near -= rejected
    print(f"view_given_matrix OK ({breaks} writable views given under a view of a part "
          f"rejected, {near} near misses accepted, {near - waiting} of them in the checked "
          f"modes too and run clean, {waiting} without the checker only, {rejected} rejected on "
          f"every build)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
