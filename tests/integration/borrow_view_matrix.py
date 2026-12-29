#!/usr/bin/env python3
"""The matrix of #2696: how a view is made by how it is reached or changed.

Rows, how the view is made:
    list     a view of a global list
    string   the bytes of a global String
    map      a view of a list that is a value of a global map
    handle   a view of a list of an object behind a `shared` handle
    call     the view a named function returns of the list it is given

Columns, how the change of the source reaches the view:
    named        a function called by name
    inplace      a lambda written and called in place
    stored       a function value read out of a global `var`
    returned     a lambda a function returned
    global_init  a lambda in the initializer of a global holds the view
    stage        a lambda given to a list stage (`forEach`) beside the view
    reduce       the view is the start value of `reduce`
    var_param    the view reaches the variable through a `var` view parameter

Every cell is one program, written twice: with a change that ends what the
view reads (`break`), and with a change of another place (`near`). The
table EXPECT says what each must be:

    E0377        rejected with that code and no other, with
                 --borrow-check=on and strict and, for the function that
                 carries //iron:borrow, without the checker (the route
                 `global_init` has its code in an initializer, which
                 carries no marker: the unchecked mode may accept it). A `break`
                 cell is then built without the rule and must read freed
                 memory under valgrind: the rejection stands for a real
                 failure. A `near` cell that is rejected is a "may" fact
                 of the rule (a function value of an origin the code does
                 not show) and must run clean.
    E0370        an error of every build (a view of a temporary): the
                 program cannot be built, so nothing is run.
    accept       accepted in the three modes, and the program runs without
                 a memory error.
    open:#N      accepted though it reads freed memory: the open issue #N
                 holds it. The cell fails when it comes to be rejected, or
                 to run clean: change the table then.
    pending:#N   accepted and clean at run time today, and to be rejected
                 when the open issue #N is closed: change the table then.

Beside the cells, borrow_accept/view_var_parameter_near_misses.iron holds
the near misses of a view variable given for a `var` parameter (a cursor
advanced beside a list the callee adds to, a temporary String beside it, a
list the callee only reads changed after the call), and
borrow_accept/view_matrix_near_misses.iron holds the
near misses of the members of #2696 that the cells do not draw (a lambda
that reads a view of the function around it, a `var` view parameter that
is given a slice of itself, a view of a part of an argument beside a
change under another list, ...): accepted in the three modes, and it
prints its expected output without a memory error or a leak in a debug and
in a release build.

Usage: borrow_view_matrix.py IRONC TESTS_DIR [--show] [--only SUBSTRING]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

# Each source: declarations, the view type, the expression that takes the
# view, a second view of the same type (for `var_param`), the statement
# that reads a view, the function that ends what the view reads (`chg`) and
# one that changes another place (`nop`). `method`: the holder is a method
# of the object whose list the view is of.
SOURCES = {
    "list": dict(
        decls="""var xs: [String] = [name(1), name(2)]
var ys: [String] = [name(3), name(4)]
func chg() { for i in range(100) { xs.push(name(i)) } }
func nop() { for i in range(100) { ys.push(name(i)) } }
""",
        vt="View[String]", take="xs.view()", other="zs.view()",
        other_decl="val zs = [name(5), name(6)]",
        read=lambda v: f"println({v}[0].upper())"),
    "string": dict(
        decls="""var gs = name(5)
var hs = name(6)
func chg() { gs = name(7) }
func nop() { hs = name(8) }
""",
        vt="Bytes", take="gs.bytes()", other="ks.bytes()",
        other_decl="val ks = name(9)",
        read=lambda v: f'println("{{{v}[0]}}")'),
    "map": dict(
        decls="""var m = Map[String, [String]]()
var ys: [String] = [name(3), name(4)]
func chg() { m.put("k", [name(5)]) }
func nop() { for i in range(100) { ys.push(name(i)) } }
""",
        setup='m.put("k", [name(1), name(2)])',
        vt="View[String]", take='m.get("k").view()', other="zs.view()",
        other_decl="val zs = [name(5), name(6)]",
        read=lambda v: f"println({v}[0].upper())"),
    "handle": dict(
        decls="""var ys: [String] = [name(3), name(4)]
func chg() { glib.b.more() }
func nop() { for i in range(100) { ys.push(name(i)) } }
""",
        vt="View[String]", take="self.items.view()", other="zs.view()",
        other_decl="val zs = [name(5), name(6)]",
        read=lambda v: f"println({v}[0].upper())", method=True),
    "call": dict(
        decls="""var xs: [String] = [name(1), name(2)]
var ys: [String] = [name(3), name(4)]
func chg() { for i in range(100) { xs.push(name(i)) } }
func nop() { for i in range(100) { ys.push(name(i)) } }
func first(l: [String]) -> View[String] { return l.view() }
""",
        vt="View[String]", take="first(xs)", other="zs.view()",
        other_decl="val zs = [name(5), name(6)]",
        read=lambda v: f"println({v}[0].upper())"),
}

ROUTES = ["named", "inplace", "stored", "returned", "global_init", "stage", "reduce", "var_param"]


def program(source, route, ch, marker=True):
    s = SOURCES[source]
    vt, take, read = s["vt"], s["take"], s["read"]
    extra = ""
    if route == "named":
        body = f"val v = {take}\n    {ch}()\n    {read('v')}"
    elif route == "inplace":
        body = f"val v = {take}\n    func() {{ {ch}() }}()\n    {read('v')}"
    elif route == "stored":
        extra = f"var hook: func() -> Void = {ch}\n"
        body = f"val v = {take}\n    hook()\n    {read('v')}"
    elif route == "returned":
        extra = f"func mk() -> func() -> Void {{ return func() {{ {ch}() }} }}\n"
        body = f"val v = {take}\n    val h = mk()\n    h()\n    {read('v')}"
    elif route == "global_init":
        if s.get("method"):
            # A view of a list behind a handle is bound to no name (E0370):
            # the lambda gives it to a function that reads it after the
            # change.
            extra = (f"func show(v: {vt}, f: func() -> Void) {{ f()\n    {read('v')} }}\n"
                     f"val gl: func() -> Void = func() {{ show(glib.b.items.view(), {ch}) }}\n")
        else:
            extra = (f"val gl: func() -> Void = func() {{ val v = {take}\n    {ch}()\n"
                     f"    {read('v')} }}\n")
        body = "gl()"
    elif route == "stage":
        body = (f"val ints: [Int] = [1]\n    val v = {take}\n"
                f"    ints.forEach(func(i) {{ {ch}() }})\n    {read('v')}")
    elif route == "reduce":
        body = (f"val ints: [Int] = [1]\n"
                f"    val r = ints.reduce({take}, func(v: {vt}, i: Int) -> {vt} {{ {ch}()\n"
                f"        {read('v')}\n        return v }})\n    {read('r')}")
    elif route == "var_param":
        extra = f"func setv(var dst: {vt}, src: {vt}) {{ dst = src }}\n"
        body = (f"{s['other_decl']}\n    var r = {s['other']}\n    setv(r, {take})\n"
                f"    {ch}()\n    {read('r')}")
    else:
        raise ValueError(route)
    mark = "//iron:borrow\n" if marker else ""
    setup = s.get("setup", "")
    if s.get("method") and route != "global_init":
        holder = f"""object Book {{
    var items: [String]
    init() {{ self.items = [name(30), name(31)] }}
    func hold() {{
    {body}
    }}
    func more() {{ for i in range(100) {{ self.items.push(name(i)) }} }}
}}
object Lib {{
    var b: shared Book
    init(b: shared Book) {{ self.b = b }}
}}
var glib: Lib = Lib(shared Book())
"""
        # (The clash of the method is placed where it is called.)
        main = f"{mark}func main() {{ glib.b.hold() }}\n"
        return NAME + holder + s["decls"] + extra + main
    if s.get("method"):
        holder = """object Book {
    var items: [String]
    init() { self.items = [name(30), name(31)] }
    func more() { for i in range(100) { self.items.push(name(i)) } }
}
object Lib {
    var b: shared Book
    init(b: shared Book) { self.b = b }
}
var glib: Lib = Lib(shared Book())
"""
        return NAME + holder + s["decls"] + extra + f"{mark}func main() {{\n    {body}\n}}\n"
    return (NAME + s["decls"] + extra +
            f"{mark}func main() {{\n    {setup}\n    {body}\n}}\n")


# (source, route) -> (break, near). See the module comment.
MAY = "E0377"        # a near miss rejected by a "may" fact
EXPECT = {}
for _source in ("list", "string", "handle", "call"):
    for _route in ROUTES:
        EXPECT[(_source, _route)] = ("E0377", "accept")
    # A function value read out of storage, and the result of a call, are
    # functions of an origin the code does not show: they may change
    # every place they can reach (#2376).
    EXPECT[(_source, "stored")] = ("E0377", MAY)
    EXPECT[(_source, "returned")] = ("E0377", MAY)
# `m.get(k)` is a copy of the value, a temporary: a view of it is bound to
# no name (E0370), whatever happens afterwards.
for _route in ROUTES:
    EXPECT[("map", _route)] = ("E0370", "E0370")
EXPECT[("map", "stored")] = ("E0370+E0377", "E0370+E0377")


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def codes(out):
    return sorted(set(re.findall(r"error\[(E\d+)\]", out)))


def observe(ironc, work, source, route, kind):
    """What the compiler and the program do: (verdict, fails at run time)."""
    ch = "chg" if kind == "break" else "nop"
    name = f"{source}_{route}_{kind}"
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(program(source, route, ch))
    verdicts = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        if rc == 124:
            return "timeout", None, out
        verdicts.append("accept" if rc == 0 else "+".join(codes(out)) or f"rc={rc}")
    # The code of the route `global_init` is in an initializer, which carries
    # no marker: the unchecked mode reads it for the errors of every build
    # only, and may accept what the checker rejects (#2639).
    unmarked = route == "global_init" and verdicts[0] == "accept"
    if len(set(verdicts[1:] if unmarked else verdicts)) != 1:
        return "modes differ: " + " / ".join(verdicts), None, ""
    verdict = verdicts[1]
    # Built without the rule: no marker, and no error of every build.
    bare = os.path.join(work, name + "_bare.iron")
    with open(bare, "w") as f:
        f.write(program(source, route, ch, marker=False))
    rc, out = run([ironc, "build", "--no-borrow-check", bare, "-o", name + ".bin"], work)
    if rc != 0:
        return verdict, None, "does not build without the rule:\n" + out[:2000]
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, name + ".bin")],
                  work)
    fails = bool(re.search(r"Invalid (read|write)", out)) or rc != 0
    return verdict, fails, out[:2000]


def near_misses(ironc, tests, work, name="view_matrix_near_misses"):
    """An accepted fixture: a list of failures."""
    path = os.path.join(tests, "integration", "borrow_accept", name + ".iron")
    if not os.path.isfile(path):
        return [f"missing fixture: {path}"]
    with open(path[:-len(".iron")] + ".expected") as f:
        expected = f.read()
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        if rc != 0:
            return [f"near misses rejected ({' '.join(mode) or 'default'}):\n{out[:2000]}"]
    for flavor in ([], ["--release"]):
        what = " ".join(flavor) or "default"
        rc, out = run([ironc, "build", "--borrow-check=off"] + flavor + [path, "-o", "near.bin"], work)
        if rc != 0:
            return [f"near misses do not build ({what}):\n{out[:2000]}"]
        p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                            "--errors-for-leak-kinds=definite", os.path.join(work, "near.bin")],
                           cwd=work, capture_output=True, text=True, timeout=600)
        if p.returncode != 0 or p.stderr:
            return [f"near misses: memory error, leak or failure ({what}, exit "
                    f"{p.returncode}):\n{p.stderr[:2000]}"]
        if p.stdout != expected:
            return [f"near misses: unexpected output ({what}):\n{p.stdout}"]
    return []


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    if not shutil.which("valgrind"):
        print("borrow_view_matrix SKIPPED (no valgrind)")
        return 0
    ironc = os.path.abspath(sys.argv[1])
    tests = os.path.abspath(sys.argv[2])
    show = "--show" in sys.argv
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    cells = [(s, r, k) for s in SOURCES for r in ROUTES for k in ("break", "near")
             if only in f"{s}_{r}_{k}"]
    failures = []
    counts = {"rejected": 0, "accepted": 0, "open": 0}
    with tempfile.TemporaryDirectory() as work:
        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            results = list(pool.map(lambda c: observe(ironc, work, *c), cells))
        if not show and not only:
            failures += near_misses(ironc, tests, work)
            failures += near_misses(ironc, tests, work, "view_var_parameter_near_misses")
    for (source, route, kind), (verdict, fails, out) in zip(cells, results):
        cell = f"{source} x {route} ({kind})"
        if show:
            print(f'{cell:36} {verdict:14} fails={fails}')
            continue
        want = EXPECT.get((source, route), (None, None))[0 if kind == "break" else 1]
        if want is None:
            failures.append(f"{cell}: no entry in EXPECT")
            continue
        if want.startswith("pending:"):
            counts["open"] += 1
            if verdict != "accept":
                failures.append(f"{cell}: {want} is closed ({verdict}): change the table")
            elif fails or fails is None:
                failures.append(f"{cell}: accepted and wrong at run time\n{out}")
        elif want.startswith("open:"):
            counts["open"] += 1
            if verdict != "accept":
                failures.append(f"{cell}: {want} is closed ({verdict}): change the table")
            elif not fails:
                failures.append(f"{cell}: {want} no longer fails at run time: change the table")
        elif want == "accept":
            counts["accepted"] += 1
            if verdict != "accept":
                failures.append(f"{cell}: rejected ({verdict}), expected to be accepted")
            elif fails or fails is None:
                failures.append(f"{cell}: accepted and wrong at run time\n{out}")
        else:
            counts["rejected"] += 1
            if verdict != want:
                failures.append(f"{cell}: {verdict}, expected {want}")
            elif want.startswith("E0370"):
                pass
            elif fails is None:
                failures.append(f"{cell}: {out}")
            elif kind == "break" and not fails:
                failures.append(f"{cell}: rejected, and runs clean without the rule\n{out}")
            elif kind == "near" and fails:
                failures.append(f"{cell}: a near miss that is wrong at run time\n{out}")
    if show:
        return 0
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    print(f"borrow_view_matrix OK ({len(cells)} cells: {counts['rejected']} rejected, "
          f"{counts['accepted']} accepted and clean, {counts['open']} held by an open issue; "
          f"near misses clean)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
