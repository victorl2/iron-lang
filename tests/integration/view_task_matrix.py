#!/usr/bin/env python3
"""The matrix of #2843: a task that changes what a view is a view of, by what
the view is of and by how the task makes the change.

The block of a `spawn` may run from the `spawn` on, beside the code that
follows it. What it changes is changed at the `spawn` for every view the
function holds, and again at the `await` of its handle (the block has run
by then) for a view taken in between: E0370 on every build, as for the
same change written as a statement. What a function the block calls
changes by itself (a global) is E0377 on every build, as for the call
written as a statement (#2840), and so is the call of a function that
starts a task whose block makes the change: what the block of a task
changes is a change the function that starts it makes.

Rows, what the view is of: ROWS below. Columns, how the task makes the
change: columns() below (the columns that need a list of objects, or a
global, exist for the rows that have one).

Two more tables. How the task is awaited (AWAITS, for the local String and
the three globals): a `var` handle, a handle moved to another name or taken
where it is awaited, an `await` in a lambda the function runs, in another
task, in an `if`, and in a deferred statement for a task with a result.
And the function that starts the task holding a view parameter
(PARAM_TASKS by PARAM_ROWS): the caller gives a view of the global the
task changes, and the clash is the caller's, E0377 on every build; its
near miss gives a view of a twin.

UNTIED: a view taken while a task may run whose end the check cannot tie
to its `spawn`. The thread rule rejects it with the checker, and a default
build accepts it and pins the view while it is read (#3004): what the
programs do is `view_task_pins/matrix.py`. DEEP: nests and chains of tasks
whose check must not read a block once for every way to reach it.

Each cell is a program of its own:

    break    the view is taken, the task is started and awaited, the view
             is read: the code of the column (E0370 or E0377) in the
             unchecked mode, with --borrow-check=on and with strict.
    between  (columns whose task is started and awaited in the function
             that holds the view) the view is taken after the `spawn` and
             before the `await`, and read after the `await`: the same.
    before   the view is read before the `spawn` only.
    again    the view is read before the `spawn`, and taken again and read
             after the `await`.

`before` and `again` are accepted by a build without the checker and the program runs
without a memory error. With the checker on they are accepted too, or are
rejected by the thread rule alone (E0379, E0380: a task that writes a
global, a writable view shared with a task), never by a view rule.

E0370 and E0377 are errors of every build, so a `break` cell cannot be
built to show what it did before: `--emit DIR` writes every cell as a
program, to be built by a compiler without the rule (each `break` and
`between` cell that such a compiler accepts reads freed memory there,
except a task that is never awaited, where it depends on the schedule).

Usage: view_task_matrix.py IRONC [--keep DIR] [--emit DIR]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

HEAD = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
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
var gss: [String] = [name(1), name(2)]
var gxs: [In] = [In(1), In(2)]
var gs: String = name(3)
func clobber(w: ViewMut[In]) { w[0] = In(7) }
"""

GROW = "for i in range(50) { NAME.push(name(9)) }"
# What the view is of: (statements, the view, the read of it, the change as
# a statement, a function that makes it through a `var` parameter, the call
# of that function, a function that makes it to the global by itself, the
# list of objects a writable view is taken of).
ROWS = {
    "local_list": (["var xs = [name(1), name(2)]"], "xs.view()", "println(v[0])",
                   GROW.replace("NAME", "xs"),
                   "func chg(var p: [String]) { " + GROW.replace("NAME", "p") + " }", "chg(xs)",
                   None, None),
    "local_part": (["var rows = [In(1), In(2)]"], "rows[0].items.view()", "println(v[0])",
                   "rows[0].items = [name(4)]",
                   "func chg(var p: [In]) { p[0].items = [name(4)] }", "chg(rows)", None, "rows"),
    "local_bytes": (["var rows = [In(1), In(2)]"], "rows[0].label.bytes()", 'println("{v[0]}")',
                    "rows[0].label = name(5)",
                    "func chg(var p: [In]) { p[0].label = name(5) }", "chg(rows)", None, "rows"),
    "local_string": (["var s = name(1)"], "s.bytes()", 'println("{v[0]}")',
                     "s = name(6)", "func chg(var p: String) { p = name(6) }", "chg(s)",
                     None, None),
    "local_field": (["var h = Holder()"], "h.rows[0].items.view()", "println(v[0])",
                    "h.rows[0].items = [name(4)]",
                    "func chg(var p: Holder) { p.rows[0].items = [name(4)] }", "chg(h)",
                    None, "h.rows"),
    "global_list": ([], "gss.view()", "println(v[0])",
                    GROW.replace("NAME", "gss"),
                    "func chg(var p: [String]) { " + GROW.replace("NAME", "p") + " }", "chg(gss)",
                    "func gchg() { " + GROW.replace("NAME", "gss") + " }", None),
    "global_part": ([], "gxs[0].items.view()", "println(v[0])",
                    "gxs[0].items = [name(4)]",
                    "func chg(var p: [In]) { p[0].items = [name(4)] }", "chg(gxs)",
                    "func gchg() { gxs[0].items = [name(4)] }", "gxs"),
    "global_string": ([], "gs.bytes()", 'println("{v[0]}")',
                      "gs = name(6)", "func chg(var p: String) { p = name(6) }", "chg(gs)",
                      "func gchg() { gs = name(6) }", None),
}
THREAD_RULE = {"E0379", "E0380"}


def columns(row):
    """column -> (declarations, statements before the view, the statements
    that start the task and wait for it, the code of the break)."""
    _, _, _, stmt, vdecl, vcall, gdecl, objects = ROWS[row]

    def task(body):
        return ['val t = spawn("a") { ' + body + " }", "await t"]

    c = {
        "stmt": ("", [], task(stmt), "E0370"),
        "result": ("", [], ['val t = spawn("a") { ' + stmt + "  return 1 }", "val r = await t"],
                   "E0370"),
        "var_param": (vdecl, [], task(vcall), "E0370"),
        "nested": ("", [], task('val u = spawn("b") { ' + stmt + " }  await u"), "E0370"),
        "in_if": ("", [], task("if name(1).len() > 3 { " + stmt + " }"), "E0370"),
        "in_loop": ("", [], ["for k in range(2) {"] + task(stmt) + ["}"], "E0370"),
    }
    if "string" in row:
        # (a list cannot be captured by a task that is not awaited, E0328)
        c["bare"] = ("", [], ['spawn("a") { ' + stmt + " }"], "E0370")
        c["nested_bare"] = ("", [], task('spawn("b") { ' + stmt + " }"), "E0370")
    if objects:
        c["view_mut"] = ("", [f"val m = {objects}.view_mut()"], task("m[0] = In(7)"), "E0370")
        c["given"] = ("", [], task(f"clobber({objects}.view_mut())"), "E0370")
        c["own_view_mut"] = ("", [], task(f"val m = {objects}.view_mut()  m[0] = In(7)"), "E0370")
    if gdecl:
        start = 'func start() { val t = spawn("a") { ' + stmt + " }  await t }"
        c["gfunc"] = (gdecl, [], task("gchg()"), "E0377")
        c["gchain"] = (gdecl + "\nfunc job() -> Int { gchg()  return 1 }", [],
                       ['val t = spawn("a") { return job() }', "val r = await t"], "E0377")
        c["starter"] = (gdecl + '\nfunc start() { val t = spawn("a") { gchg() }  await t }', [],
                        ["start()"], "E0377")
        c["starter_stmt"] = (start, [], ["start()"], "E0377")
        c["starter_chain"] = (start + "\nfunc outer() { start() }", [], ["outer()"], "E0377")
        c["starter_value"] = (start, ["val f = start"], ["f()"], "E0377")
        c["starter_lambda"] = ("", ['val f = func() { val t = spawn("a") { ' + stmt
                                    + " }  await t }"], ["f()"], "E0370")
        c["starter_method"] = ("object Tool {\n    val k: Int\n    readonly func start() { "
                               'val t = spawn("a") { ' + stmt + " }  await t }\n}",
                               ["val tool = Tool(1)"], ["tool.start()"], "E0377")
        c["starter_nested"] = ('func start() { val t = spawn("a") { val u = spawn("b") { ' + stmt
                               + " }  await u }  await t }", [], ["start()"], "E0377")
        if "string" in row:
            c["starter_bare"] = ('func start() { spawn("a") { ' + stmt + " } }", [], ["start()"],
                                 "E0377")
        else:
            # (the lambda captures nothing: a list is a global here)
            del c["starter_lambda"]
    return c


# How the task is awaited, for a view of each of the three Strings and
# lists a task that is not awaited at once may capture (the local String
# and the globals): (the statements from the `spawn` to the `await`, with
# VIEW where the view is taken in a `between` cell).
AWAITS = {
    "var_handle": ['var t = spawn("a") { CHANGE }', "VIEW", "await t"],
    "moved": ['val t = spawn("a") { CHANGE }', "val u = t.take()", "VIEW", "await u"],
    "take_inline": ['val t = spawn("a") { CHANGE }', "VIEW", "await t.take()"],
    "in_lambda": ['val t = spawn("a") { CHANGE }', "VIEW", "run(func() { await t })"],
    "in_task": ['val t = spawn("a") { CHANGE }', "VIEW",
                'val u = spawn("b") { await t }', "await u"],
    "in_if": ['val t = spawn("a") { CHANGE }', "VIEW", "if name(1).len() > 3 { await t }"],
    "result_deferred": ['val t = spawn("a") { CHANGE  return 1 }', "VIEW",
                        "defer { READ }", "defer { val r = await t }"],
}
AWAIT_ROWS = ("local_string", "global_list", "global_part", "global_string")
AWAIT_HEAD = "func run(f: func() -> Void) { f() }\n"

# The function that starts the task holds a view parameter, and the caller
# gives it a view of the global the task changes: the clash is the
# caller's, E0377 on every build, as it is when the change is a statement
# of that function. `near`: the caller gives a view of a twin.
PARAM_TASKS = {
    "stmt": 'val t = spawn("a") { CHANGE }\n    await t',
    "result": 'val t = spawn("a") { CHANGE  return 1 }\n    val r = await t',
    "nested": 'val t = spawn("a") { val u = spawn("b") { CHANGE }  await u }\n    await t',
    "in_loop": 'for k in range(2) {\n        val t = spawn("a") { CHANGE }\n        await t\n    }',
    "function": 'val t = spawn("a") { gchg() }\n    await t',
}
PARAM_ROWS = {
    "global_list": ("View[String]", "gss.view()", "gtwin.view()",
                    "var gtwin: [String] = [name(5), name(6)]"),
    "global_part": ("View[String]", "gxs[0].items.view()", "gtwin[0].items.view()",
                    "var gtwin: [In] = [In(5), In(6)]"),
    "global_string": ("View[UInt8]", "gs.bytes()", "gtwin.bytes()", "var gtwin: String = name(7)"),
}

# The view is taken while the task may run, and the task ends at an `await`
# (or a message) that the view check cannot tie to the `spawn`. A build
# without the checker accepts each and stops the task that changes what a
# view reads (#3004); the checker rejects it by the thread rule alone. Not run here:
# which of the two threads is first is not said. `view_task_pins/matrix.py`
# runs the same handles with the order set by a channel.
UNTIED_HEAD = """func start() -> Task[Int] {
    val t = spawn("a") { gs = name(6)  return 1 }
    return t.take()
}
func wait(var hs: [Task[Int]]) -> Int { return await hs.pop() }
object Job {
    var t: Task[Int]
    init() { self.t = start() }
}
"""
UNTIED = {
    "handle_in_list": ["var hs: [Task[Int]] = []",
                       'val t = spawn("a") { gs = name(6)  return 1 }', "hs.push(t.take())",
                       "val v = gs.bytes()", "val r = await hs.pop()", 'println("{v[0]} {r}")'],
    "handle_to_function": ["var hs: [Task[Int]] = []",
                           'val t = spawn("a") { gs = name(6)  return 1 }', "hs.push(t.take())",
                           "val v = gs.bytes()", "val r = wait(hs)", 'println("{v[0]} {r}")'],
    "handle_returned": ["val t = start()", "val v = gs.bytes()", "val r = await t",
                        'println("{v[0]} {r}")'],
    "handle_in_field": ["var j = Job()", "val v = gs.bytes()", "val r = await j.t",
                        'println("{v[0]} {r}")'],
    "handle_assigned": ['val t = spawn("a") { gs = name(6)  return 1 }',
                        'var u = spawn("b") { return 2 }', "val q = await u", "u = t.take()",
                        "val v = gs.bytes()", "val r = await u", 'println("{v[0]} {r} {q}")'],
}


def deep(kind, n):
    """Programs whose check read a block twice for every level of a nest of
    tasks (#2843): each must be checked within the time limit of a run.
    `nest`: n tasks inside one another, each awaited in the one around it,
    the innermost adds to another list than the one viewed (accepted, or
    to the same list: E0370). `twice`: a chain of n tasks, each of which
    awaits the one before it twice (the handles are captured by tasks that
    are not awaited in their block: rejected for that)."""
    if kind in ("nest", "nest_break"):
        target = "xs" if kind == "nest_break" else "ys"
        inner = f"{target}.push(name(9))"
        for k in range(n, 0, -1):
            inner = f'val t{k} = spawn("n{k}") {{ {inner} }}  await t{k}'
        body = ["var xs = [name(1)]", "var ys = [name(2)]", "val v = xs.view()", inner,
                'println("{v[0]} {ys.len()}")']
    else:
        body = ["val v = gs.bytes()", 'val t0 = spawn("a") { gs = name(6)  return 1 }']
        for k in range(1, n + 1):
            body.append(f'val t{k} = spawn("b") {{ val a = await t{k - 1}  val b = await t{k - 1}'
                        "  return a + b }")
        body += [f"val r = await t{n}", 'println("{v[0]} {r}")']
    return HEAD + "func main() {\n" + "\n".join("    " + x for x in body) + "\n}\n"


DEEP = {"nest": (24, 0), "nest_break": (24, 1), "twice": (24, 1)}


def check_deep(ironc, work, kind):
    n, want = DEEP[kind]
    path = os.path.join(work, f"deep__{kind}.iron")
    with open(path, "w") as f:
        f.write(deep(kind, n))
    failures = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"]):
        rc, out = run([ironc, "check", path] + mode, work, timeout=120)
        if rc != want and not (mode and rc == 1):
            failures.append(f"deep__{kind} ({' '.join(mode) or 'default'}): exit {rc}, expected "
                            f"{want}\n{out[:800]}")
    return failures

KINDS = ("break", "between", "before", "again")


def check_untied(ironc, work, name):
    path = os.path.join(work, f"untied__{name}.iron")
    with open(path, "w") as f:
        f.write(HEAD + UNTIED_HEAD + "func main() {\n" + "\n".join("    " + x for x in UNTIED[name])
                + "\n}\n")
    failures = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        codes = set(re.findall(r"error\[(E\d+)\]", out))
        shown = " ".join(mode) or "default"
        if '--borrow-check=off' in mode and rc != 0:
            failures.append(f"untied__{name} ({shown}): the view check rejects it, or the program "
                            f"is wrong (exit {rc}, {sorted(codes)})\n{out[:1200]}")
        if '--borrow-check=off' not in mode and (rc != 1 or not codes or codes - THREAD_RULE):
            failures.append(f"untied__{name} ({shown}): not rejected by the thread rule alone "
                            f"(exit {rc}, {sorted(codes)})\n{out[:1200]}")
    return failures


def await_cell(row, how, kind):
    setup, take, read, stmt, _, _, gdecl, _ = ROWS[row]
    lines = AWAITS[how]
    code, decl = "E0370", ""
    if "string" not in row:
        # (a list is not captured by a task that is not awaited where it
        # is started, E0328: the block calls a function that changes it)
        stmt, code, decl = "gchg()", "E0377", gdecl + "\n"
    if how == "result_deferred" and kind != "between":
        return None
    view = f"val v = {take}"
    body = []
    for x in lines:
        x = x.replace("CHANGE", stmt).replace("READ", read)
        if x == "VIEW":
            if kind == "between":
                body.append(view)
            continue
        body.append(x)
    if kind == "break":
        body = [view] + body + [read]
    elif kind == "before":
        body = [view, read] + body
    elif kind == "again":
        body = [view, read] + body + [f"val w = {take}", read.replace("v[", "w[")]
    elif how != "result_deferred":
        body.append(read)
    text = (HEAD + AWAIT_HEAD + decl + "func main() {\n"
            + "\n".join("    " + x for x in setup + body) + "\n}\n")
    return text, code if kind in ("break", "between") else None


def param_cell(row, task, kind):
    _, _, read, stmt, _, _, gdecl, _ = ROWS[row]
    vt, given, twin, twin_decl = PARAM_ROWS[row]
    body = PARAM_TASKS[task].replace("CHANGE", stmt)
    text = (HEAD + twin_decl + "\n" + gdecl + "\n"
            + f"func use(v: {vt}) {{\n    {body}\n    {read}\n}}\n"
            + f"func main() {{\n    use({given if kind == 'break' else twin})\n}}\n")
    return text, "E0377" if kind == "break" else None


def cell(row, column, kind):
    """The program of a cell and the code it is rejected with (None: it is
    accepted); None when the column has no such cell."""
    setup, take, read, _, _, _, _, _ = ROWS[row]
    decl, before, change, code = columns(row)[column]
    view = f"val v = {take}"
    if kind == "break":
        body = setup + before + [view] + change + [read]
    elif kind == "before":
        body = setup + before + [view, read] + change
    elif kind == "again":
        body = setup + before + [view, read] + change + [f"val w = {take}",
                                                           read.replace("v[", "w[")]
    else:
        if not change[0].startswith("val t = spawn") or not change[-1].endswith("await t"):
            return None
        body = setup + before + change[:-1] + [view, change[-1], read]
    text = HEAD + decl + "\nfunc main() {\n" + "\n".join("    " + x for x in body) + "\n}\n"
    return text, code if kind in ("break", "between") else None


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def check_cell(ironc, work, row, column, kind):
    """The failures of one cell; None when there is no such cell."""
    if column.startswith("await:"):
        made = await_cell(row, column[6:], kind)
    elif column.startswith("param:"):
        made = param_cell(row, column[6:], kind)
    else:
        made = cell(row, column, kind)
    if made is None:
        return None
    text, code = made
    stem = f"{row}__{column.replace(':', '_')}__{kind}"
    path = os.path.join(work, stem + ".iron")
    with open(path, "w") as f:
        f.write(text)
    failures = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        codes = set(re.findall(r"error\[(E\d+)\]", out))
        shown = " ".join(mode) or "default"
        if code:
            allowed = {code} | (THREAD_RULE if '--borrow-check=off' not in mode else set())
            if rc != 1 or code not in codes or codes - allowed:
                failures.append(f"{stem} ({shown}): not rejected with {code} "
                                f"(exit {rc}, {sorted(codes)})\n{out[:1200]}")
        elif '--borrow-check=off' in mode:
            if rc != 0:
                failures.append(f"{stem} ({shown}): a near miss that is rejected "
                                f"(exit {rc}, {sorted(codes)})\n{out[:1200]}")
        elif (rc != 0 and not codes) or codes - THREAD_RULE:
            failures.append(f"{stem} ({shown}): a near miss that a view rule rejects "
                            f"(exit {rc}, {sorted(codes)})\n{out[:1200]}")
    if code or failures:
        return failures
    rc, out = run([ironc, "build", "--borrow-check=off", path, "-o", stem + ".bin"], work)
    if rc != 0:
        return [f"{stem}: does not build\n{out[:1200]}"]
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, stem + ".bin")],
                  work)
    if rc != 0:
        return [f"{stem}: a near miss that is wrong at run time (exit {rc})\n{out[-1500:]}"]
    return []


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    jobs = [(r, c, k) for r in ROWS for c in columns(r) for k in KINDS]
    jobs += [(r, "await:" + a, k) for r in AWAIT_ROWS for a in AWAITS for k in KINDS]
    jobs += [(r, "param:" + t, k) for r in PARAM_ROWS for t in PARAM_TASKS
             for k in ("break", "before")]
    if "--emit" in sys.argv:
        out = os.path.abspath(sys.argv[sys.argv.index("--emit") + 1])
        os.makedirs(out, exist_ok=True)
        for r, c, k in jobs:
            made = (await_cell(r, c[6:], k) if c.startswith("await:") else
                    param_cell(r, c[6:], k) if c.startswith("param:") else cell(r, c, k))
            if made:
                with open(os.path.join(out, f"{r}__{c.replace(':', '_')}__{k}.iron"), "w") as f:
                    f.write(made[0])
        return 0
    if not shutil.which("valgrind"):
        print("view_task_matrix SKIPPED (no valgrind)")
        return 0
    ironc = os.path.abspath(sys.argv[1])
    failures = []
    count = {k: 0 for k in KINDS}
    with tempfile.TemporaryDirectory() as temporary:
        work = temporary
        if "--keep" in sys.argv:
            work = os.path.abspath(sys.argv[sys.argv.index("--keep") + 1])
            os.makedirs(work, exist_ok=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            for job, found in zip(jobs, pool.map(lambda j: check_cell(ironc, work, *j), jobs)):
                if found is None:
                    continue
                count[job[2]] += 1
                failures += found
        for name in UNTIED:
            failures += check_untied(ironc, work, name)
        for kind in DEEP:
            failures += check_deep(ironc, work, kind)
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    print(f"view_task_matrix OK ({count['break']} changes made by a task under a view and "
          f"{count['between']} views taken while the task may run rejected in the three modes, "
          f"{count['before'] + count['again']} near misses accepted by a build without the checker and run "
          f"clean, {len(UNTIED)} awaits the check cannot tie, {len(DEEP)} deep nests of tasks checked in time)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
