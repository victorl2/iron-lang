#!/usr/bin/env python3
"""The matrix of #2745: how a list is changed by how it is reached, while a
view of it is in use.

Columns, the change: every method in LIST_CHANGES of borrow_builtins.c, an
element assigned (`xs[0] = v`) and the list assigned (`xs = [...]`).
Rows, how the list is reached: ROWS below. Three views: the bytes of a
String element, a view of a list of Strings, a view of a list of numbers.

A row and a view are two programs with one function per cell:

    break   the change, then the view is read: E0370 on the marked line and
            no other error, without the checker, with --borrow-check=on and
            with strict.
    near    the view is read before the change and not after it, and the
            same change is made to another list under the view: accepted in
            the three modes, and it runs without a memory error or a leak.

E0370 is an error of every build, so a `break` cell cannot be built to show
that it reads freed memory; `set_unchecked` and `free` did in a default
build before they were changes (#2745).

A method added to LIST_CHANGES fails this test until it is a column here or
is named in NOT_A_CHANGE with the reason.

Usage: view_change_matrix.py IRONC REPOSITORY [--keep DIR]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

# In LIST_CHANGES, and not a change that ends a view when it is called.
NOT_A_CHANGE = {
    "view_mut": "a writable view alone does not end the other views (manual 2.3.1)",
    "spare": "takes a view of new room; borrow/view_list_spare_* hold it",
    "commit": "used with spare()",
}

# The change of the list L; V is a new element, W a new list.
OPS = {
    "push": "L.push(V)", "pop": "L.pop()", "set": "L.set(0, V)",
    "set_unchecked": "L.set_unchecked(0, V)", "insert": "L.insert(0, V)",
    "remove": "L.remove(0)", "clear": "L.clear()", "reverse": "L.reverse()",
    "sort": "L.sort()", "sort_by": "L.sort_by(rank)",
    "take": "val taken = L.take()\n    println(\"{taken.len()}\")",
    "free": "L.free()", "index": "L[0] = V", "assign": "L = W",
}
# Accepted near misses that an open issue holds: checked like the others and
# left out of the program that is run. (row, change, element) -> issue; the
# element "" is any. Take the entry out when the issue is closed.
HELD = {}
# (they change the length, or need a list with storage of its own)
NOT_FIXED = {"push", "pop", "insert", "remove", "clear", "take", "free", "sort_by"}
NOT_BOUNDED = {"take", "free", "sort_by"}                           # E0211, E0220: a plain value

ELEMENTS = {
    "String": dict(first="[name(1), name(2)]", other="[name(3), name(4)]", v="name(7)",
                   w="[name(8), name(9)]", rank="String { return x }"),
    "Int": dict(first="[1, 2]", other="[3, 4]", v="7", w="[8, 9]", rank="Int { return 0 - x }"),
}
VIEWS = {"bytes": ("String", "[0].bytes()"), "view": ("String", ".view()"),
         "numbers": ("Int", ".view()")}
ROWS = ["local", "field", "nested", "global", "fixed", "bounded", "lambda", "loop", "method",
        "var_param"]


def head(elem, methods=""):
    e = ELEMENTS[elem]
    return f"""func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
func run(f: func() -> Void) {{ f() }}
func rank(x: {elem}) -> {e['rank']}
object Row {{
    var items: [{elem}]
    init(items: [{elem}]) {{ self.items = items.copy() }}
{methods}}}
object Table {{
    var rows: [Row]
    init(items: [{elem}]) {{ self.rows = [Row(items), Row(items)] }}
}}
var gxs: [{elem}] = {e['first']}
var gys: [{elem}] = {e['other']}
"""


def ops_of(row):
    skip = NOT_FIXED if row == "fixed" else NOT_BOUNDED if row == "bounded" else set()
    return [o for o in OPS if o not in skip]


def cell(row, view, op, kind):
    """(declarations, function) of one cell; the function is named after it.
    The declarations of the row `method` are methods of Row."""
    elem, take = VIEWS[view]
    e = ELEMENTS[elem]
    fn = f"{kind}_{op}"
    one, two = "xs", "ys"
    typ = {"fixed": f"[{elem}; 2]", "bounded": f"[{elem}; <=4]"}.get(row, f"[{elem}]")
    setup = [f"var xs: {typ} = {e['first']}", f"var ys: {typ} = {e['other']}"]
    if row in ("field", "method"):
        setup = [f"var a = Row({e['first']})", f"var b = Row({e['other']})"]
        one, two = "a.items", "b.items"
    elif row == "nested":
        setup = [f"var a = Table({e['first']})", f"var b = Table({e['other']})"]
        one, two = "a.rows[0].items", "b.rows[0].items"
    elif row == "global":
        setup = [f"gxs = {e['first']}", f"gys = {e['other']}"]
        one, two = "gxs", "gys"
    target = two if kind == "other" else one

    def change(place):
        return OPS[op].replace("L", place, 1).replace("V", e["v"]).replace("W", e["w"])
    decls = ""
    if row == "method":
        decls = f"func put_{fn}() {{\n    {change('self.items')}\n}}\n"
        change_line = f"{target.split('.')[0]}.put_{fn}()"
    elif row == "var_param":
        decls = f"func change_{fn}(var zs: [{elem}]) {{\n    {change('zs')}\n}}\n"
        change_line = f"change_{fn}({target})"
    elif row == "lambda":
        change_line = "run(func() { " + change(target).replace("\n    ", "\n        ") + " })"
    else:
        change_line = change(target)
    if kind == "break":
        first, _, rest = change_line.partition("\n")
        change_line = first + " // E0370" + ("\n" + rest if rest else "")
    take_line = f"val v = {one}{take}"
    read = 'println("{v[0]}")'
    body = [take_line, read, change_line] if kind == "before" else [take_line, change_line, read]
    if row == "loop":
        body = ["for turn in range(2) {"] + ["    " + x for x in body] + ["}"]
        if kind == "before":
            # (the list is filled again: the next turn reads its element 0)
            body.insert(-1, f"    {one} = {e['first']}")
    lines = "\n".join("    " + x for x in setup + body)
    return decls, f"func {fn}() {{\n{lines}\n}}\n"


def held(row, view, op):
    return (row, op, "") in HELD or (row, op, VIEWS[view][0]) in HELD


def program(row, view, kinds, runs=False):
    decls, funcs, calls = "", "", ""
    for op in ops_of(row):
        if runs and held(row, view, op):
            continue
        for kind in kinds:
            d, f = cell(row, view, op, kind)
            decls += d
            funcs += f
            calls += f"    {kind}_{op}()\n"
    if row == "method":
        opening = head(VIEWS[view][0], decls)
    else:
        opening = head(VIEWS[view][0]) + decls
    return opening + funcs + f"func main() {{\n{calls}}}\n"


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def check_program(ironc, work, row, view, group):
    """The failures of one program."""
    kinds = ["break"] if group == "break" else ["before", "other"]
    text = program(row, view, kinds)
    stem = f"{row}_{view}_{group}"
    path = os.path.join(work, stem + ".iron")
    with open(path, "w") as f:
        f.write(text)
    lines = text.split("\n")
    want = [("E0370", i) for i, l in enumerate(lines, 1) if l.endswith("// E0370")]
    if group == "break" and len(want) != len(ops_of(row)):
        return [f"{stem}: {len(want)} marked lines for {len(ops_of(row))} changes"]
    failures = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        got = [(c, int(n)) for c, n in
               re.findall(r"error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out)]
        shown = " ".join(mode) or "default"
        for code, n in sorted(set(want) - set(got), key=lambda x: x[1]):
            failures.append(f"{stem} ({shown}): no {code} for `{lines[n - 1].strip()}`")
        for code, n in sorted(set(got) - set(want), key=lambda x: x[1]):
            failures.append(f"{stem} ({shown}): unexpected {code} for `{lines[n - 1].strip()}`")
        if rc != (1 if want else 0):
            failures.append(f"{stem} ({shown}): exit {rc}\n{out[:1500]}")
    if want or failures:
        return failures
    with open(path, "w") as f:
        f.write(program(row, view, kinds, runs=True))
    rc, out = run([ironc, "build", "--borrow-check=off", path, "-o", stem + ".bin"], work)
    if rc != 0:
        return [f"{stem}: does not build\n{out[:1500]}"]
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                   "--errors-for-leak-kinds=definite,indirect",
                   os.path.join(work, stem + ".bin")], work)
    if rc != 0:
        return [f"{stem}: a near miss that is wrong at run time (exit {rc})\n{out[-2000:]}"]
    return []


def uncovered(repository):
    """The methods of LIST_CHANGES that have no column and no reason."""
    with open(os.path.join(repository, "src", "analyzer", "borrow_builtins.c")) as f:
        m = re.search(r"LIST_CHANGES\[\] = \{(.*?)\};", f.read(), re.S)
    names = re.findall(r'"(\w+)"', m.group(1)) if m else []
    if len(names) < 10:
        return ["LIST_CHANGES was not read out of borrow_builtins.c"]
    return [f"list method `{n}` changes a list and has no column in OPS and no reason in "
            "NOT_A_CHANGE" for n in names if n not in OPS and n not in NOT_A_CHANGE]


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    if not shutil.which("valgrind"):
        print("view_change_matrix SKIPPED (no valgrind)")
        return 0
    ironc, repository = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    failures = uncovered(repository)
    jobs = [(r, v, g) for r in ROWS for v in VIEWS for g in ("break", "near")]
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
    cells = sum(len(ops_of(r)) for r in ROWS) * len(VIEWS)
    waiting = 2 * sum(held(r, v, o) for r in ROWS for v in VIEWS for o in ops_of(r))
    print(f"view_change_matrix OK ({cells} changes under a view rejected, "
          f"{2 * cells} near misses accepted, {2 * cells - waiting} of them run and clean, "
          f"{waiting} held by an open issue)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
