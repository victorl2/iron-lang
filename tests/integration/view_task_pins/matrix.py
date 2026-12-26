#!/usr/bin/env python3
"""A view of a place that a running task changes (#3004).

The view check ends the views a task changes at its `spawn` and at an `await`
that names it (E0370, E0377). A task whose end the code does not show (the
handle is in a list, a field or an optional, came out of a function, or is
never awaited because the task answers over a channel) is not in its sight, so
the generated code pins what such a view reads from where it is taken to
where it is last read (iron_lir_pin_views_of_tasks). Every cell is a program
that a default check accepts, ordered by channels, never by time:

  source   what the view is of
  route    how the function that holds the view learns that the task is done
  what     stop    the task ends what the view reads, and the view is read
                   afterwards: the program stops before it is
           other   the task changes a twin of the source: runs
           early   the view is read before the task is let go, not after: runs
           late    the view is taken once the task is done: runs, new value

No cell makes an invalid read or write. `stop` cells end with the message of
the pin; the others print what they should.

Usage: matrix.py IRONC [--jobs N] [--only TEXT] [--part K/N] [--no-valgrind]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func short(i: Int) -> String { return "s{i}" }
object Row {
    var items: [String]
    var label: String
    var small: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.label = name(i)
        self.small = short(i)
    }
    func hold(var w: Wait) {
        val v = self.items.view()
        ready.send(1)
        val r = w.end()
        println("{v[0]} {r}")
    }
}
nocopy object Own {
    var items: [String]
    init(i: Int) { self.items = [name(i)] }
}
object Job {
    var t: Task[Int]
    init(var t: Task[Int]) { self.t = t.take() }
}
nocopy object Wait {
    var hs: [Task[Int]]
    init() { self.hs = [] }
    func end() -> Int { return await self.hs.pop() }
}
val ready = Channel[Int](1)
var gs: String = name(1)
var gshort: String = short(1)
var gl: [String] = [name(1), name(2)]
var gr: Row = Row(1)
var gm: [Row] = [Row(1), Row(2)]
var gn: Own = Own(1)
var gb: StringBuilder = StringBuilder()
var twin: [String] = [name(1)]
var twintext: String = name(1)
var kept: [Task[Int]] = []
func grow(var l: [String]) { for i in range(60) { l.push(name(i)) } }
func refill(m: ViewMut[Row]) { m[0].items = [name(7)] }
func row_of(l: [String]) -> View[String] { return l.view() }
func text_of(l: [String]) -> Bytes { return l[0].bytes() }
func held(v: View[String], var w: Wait) {
    ready.send(1)
    val r = w.end()
    println("{v[0]} {r}")
}
func element(w: View[String], var h: Wait) {
    val v = w[0].bytes()
    ready.send(1)
    val r = h.end()
    println("{v.to_string()} {r}")
}
func by_var(var l: [String], var h: Wait) {
    val v = l.view()
    ready.send(1)
    val r = h.end()
    println("{v[0]} {r}")
}
func by_own(o: Own, var h: Wait) {
    val v = o.items.view()
    ready.send(1)
    val r = h.end()
    println("{v[0]} {r}")
}
func by_element(l: [String], var h: Wait) {
    val v = l[0].bytes()
    ready.send(1)
    val r = h.end()
    println("{v.to_string()} {r}")
}
func by_part(o: Row, var h: Wait) {
    val v = o.items[0].bytes()
    ready.send(1)
    val r = h.end()
    println("{v.to_string()} {r}")
}
func read_first(var v: Bytes, s: String, var h: Wait) {
    ready.send(1)
    val r = h.end()
    println("{v.to_string()} {r}")
    v = s.bytes()
}
func captured(l: [String], var h: Wait) {
    val v = l.view()
    val c = Channel[Int](1)
    val u = spawn("u") { val x = c.recv()  println("{v[0]} {x}")  return 1 }
    ready.send(1)
    val r = h.end()
    c.send(r)
    val q = await u
}
func leave(var v: Bytes, s: String, var h: Wait) {
    v = s.bytes()
    ready.send(1)
    val r = h.end()
}
'''
LIST, TEXT = "v[0]", "v.to_string()"
NEW, OLD = "name number 7 long enough for the heap", "name number 1 long enough for the heap"
# the view, how it is read, the change that ends what it reads, what it reads
# before and after the change
SOURCES = {
    "text": ("gs.bytes()", TEXT, "gs = name(7)", OLD, NEW),
    "short_text": ("gshort.bytes()", TEXT, "gshort = name(7)", "s1", NEW),
    "list_replaced": ("gl.view()", LIST, "gl = [name(7)]", OLD, NEW),
    "list_grown": ("gl.view()", LIST, "grow(gl)", OLD, OLD),
    "list_popped": ("gl.view()", LIST, "val gone = gl.pop()", OLD, OLD),
    "list_cleared": ("gl.view()", LIST, "gl.clear()  gl.push(name(7))", OLD, NEW),
    "field": ("gr.items.view()", LIST, "gr.items = [name(7)]", OLD, NEW),
    "object": ("gr.items.view()", LIST, "gr = Row(7)", OLD, NEW),
    "element_list": ("gm[0].items.view()", LIST, "gm[0].items = [name(7)]", OLD, NEW),
    "element_text": ("gm[0].label.bytes()", TEXT, "gm[0] = Row(7)", OLD, NEW),
    "element_short": ("gm[0].small.bytes()", TEXT, "gm[0].small = name(7)", "s1", NEW),
    "element_moved": ("gm[0].small.bytes()", TEXT, "for i in range(60) { gm.push(Row(i)) }", "s1", "s1"),
    "through_view_mut": ("gm[0].items.view()", LIST, "val m = gm.view_mut()  m[0] = Row(7)", OLD, NEW),
    "text_by_view_mut": ("gl[0].bytes()", TEXT, "val m = gl.view_mut()  m[0] = name(7)", OLD, NEW),
    "lent_view_mut": ("gm[0].items.view()", LIST, "refill(gm.view_mut())", OLD, NEW),
    "slice": ("gl.view().slice(0, 1)", LIST, "gl = [name(7)]", OLD, NEW),
    "by_function": ("row_of(gl)", LIST, "gl = [name(7)]", OLD, NEW),
    "text_by_function": ("text_of(gl)", TEXT, "gl[0] = name(7)", OLD, NEW),
}
OTHER = "twin = [name(9)]  twintext = name(9)"
# the statements before the view is taken (TASK: the spawn, as `t`), and the
# ones that wait for the task and leave `r`
TASK = 'var t = spawn("a") {{ val x = go.recv()  change()  {tail} }}'
ONE = "return 1"
ROUTES = {
    "list": (ONE, "var hs: [Task[Int]] = []  hs.push(t.take())", "val r = await hs.pop()"),
    "global_list": (ONE, "kept.push(t.take())", "val r = drain()"),
    "field": (ONE, "var j = Job(t)", "val r = await j.t"),
    "optional": (ONE, "var o: Task[Int]? = null  o = t.take()",
                 "var r = 0  if o != null { r = await o }"),
    "assigned": (ONE, 'var u = spawn("b") { return 0 }  val q = await u  u = t.take()',
                 "val r = await u"),
    "function": (ONE, "var hs: [Task[Int]] = []  hs.push(t.take())", "val r = wait(hs)"),
    "round": (ONE, "var hs: [Task[Int]] = []  hs.push(t.take())",
              "var r = 0  while hs.len() > 0 { r = await hs.pop() }"),
    "channel": ("done.send(1)  return 1", "", "val r = done.recv()"),
}
LATE = '''func drain() -> Int { return await kept.pop() }
func wait(var hs: [Task[Int]]) -> Int { return await hs.pop() }
'''
# The holder is a function that is given the place, or a method on it.
HOLDERS = {
    "method": ("gr.hold(w)", "gr.items = [name(7)]"),
    "method_of_element": ("gm[0].hold(w)", "gm[0] = Row(7)"),
    "view_parameter": ("held(gl.view(), w)", "gl = [name(7)]"),
    "element_of_view_parameter": ("element(gl.view(), w)", "gl[0] = name(7)"),
    "var_parameter": ("by_var(gl, w)", "gl = [name(7)]"),
    "nocopy_parameter": ("by_own(gn, w)", "gn = Own(7)"),
    "element_of_by_value_list": ("by_element(gl, w)", "gl[0] = name(7)"),
    "part_of_by_value_object": ("by_part(gr, w)", "gr.items[0] = name(7)"),
    "read_by_var_view": ("var v = gl[0].bytes()  read_first(v, twintext, w)", "gl[0] = name(7)"),
    "captured_by_a_task": ("captured(gl, w)", "gl = [name(7)]"),
    "var_view_parameter": ('var v = gl[0].bytes()  leave(v, gm[1].label, w)  println("{v.to_string()} 1")',
                           "gm = [Row(7)]"),
}


def cells():
    for s, (take, read, change, old, new) in SOURCES.items():
        for route, (tail, start, wait) in ROUTES.items():
            for what in ("stop", "other", "early", "late"):
                # every route with two sources, every source with two routes
                if what != "stop" and s not in ("text", "list_replaced") and route not in ("list", "channel"):
                    continue
                view, show = f"val v = {take}", f'println("{{{read}}} {{r}}")'
                early = f'println("{{{read}}}")'
                go = "go.send(1)"
                body = {"stop": [view, go, wait, show], "other": [view, go, wait, show],
                        "early": [view, early, go, wait, 'println("{r}")'],
                        "late": [go, wait, view, show]}[what]
                out = {"stop": None, "other": f"{old} 1\n", "early": f"{old}\n1\n",
                       "late": f"{new} 1\n"}[what]
                lines = ["val go = Channel[Int](1)"]
                if route == "channel":
                    lines.append("val done = Channel[Int](1)")
                lines += [TASK.format(tail=tail), start] + body
                text = (HEAD + LATE + "func change() { " + (OTHER if what == "other" else change)
                        + " }\nfunc main() {\n" + "\n".join("    " + x for x in lines if x) + "\n}\n")
                yield f"{s}__{route}__{what}", text, out
    for h, (call, change) in HOLDERS.items():
        for what in ("stop", "other"):
            lines = ["var w = Wait()",
                     'val t = spawn("a") { val x = ready.recv()  change()  return 1 }',
                     "w.hs.push(t.take())", call]
            out = None if what == "stop" else (
                "name number 2 long enough for the heap 1\n" if h == "var_view_parameter" else f"{OLD} 1\n")
            yield (f"{h}__holder__{what}",
                   HEAD + "func change() { " + (OTHER if what == "other" else change)
                   + " }\nfunc main() {\n" + "\n".join("    " + x for x in lines) + "\n}\n", out)
    # The view is in a task, and its starter makes the change. A local that
    # a task writes. Two views of one variable, one after the other.
    task = ['val go = Channel[Int](1)', 'val on = Channel[Int](1)',
            'val t = spawn("a") { val v = gl.view()  on.send(1)  val x = go.recv()',
            '    println("{v[0]}")  return 1 }', "val a = on.recv()"]
    for what in ("stop", "other"):
        yield (f"view_in_task__starter__{what}", HEAD + "func change() { "
               + (OTHER if what == "other" else "gl = [name(7)]") + " }\nfunc main() {\n"
               + "\n".join("    " + x for x in task + ["change()", "go.send(1)", "val r = await t",
                                                      'println("{r}")']) + "\n}\n",
               None if what == "stop" else f"{OLD}\n1\n")
    local = ["var s = name(1)", "var other = name(1)", "val go = Channel[Int](1)",
             'val t = spawn("a") { val x = go.recv()  NAME = name(7)  return 1 }',
             "var hs: [Task[Int]] = []", "hs.push(t.take())", "val v = s.bytes()", "go.send(1)",
             "val r = await hs.pop()", 'println("{v.to_string()} {r} {other.len()}")']
    for what in ("stop", "other"):
        yield (f"local__list__{what}", HEAD + "func main() {\n" + "\n".join(
            "    " + x.replace("NAME", "s" if what == "stop" else "other") for x in local) + "\n}\n",
            None if what == "stop" else f"{OLD} 1 38\n")
    # The pin ends with the last read on every way there is.
    ends = {
        "branch": 'if gl.len() > 9 { println("{v[0]}") } else { go.send(1)  r = await hs.pop() }',
        "loop_left": 'for i in range(3) { println("{v[0]}")  if i == 0 { break } }  go.send(1)  r = await hs.pop()',
        "assigned_again": 'v = gm[0].items.view()  go.send(1)  r = await hs.pop()  println("{v[0]}")',
        "returned": "r = first(v)  go.send(1)  r = await hs.pop()",
        "assigned_by_call": 'go.send(1)  r = await hs.pop()  point(v, gl)  println("{v[0]}")',
        "assigned_on_every_way": 'go.send(1)  r = await hs.pop()  either(v, gl, r)  println("{v[0]}")',
        "copied_and_not_read": 'go.send(1)  r = await hs.pop()  val w = v',
        "task_that_captured_ended": 'val u = spawn("u") { return v[0].len() }  r = await u  '
                                    'go.send(1)  r = await hs.pop()',
        "length_only": 'go.send(1)  r = await hs.pop()  println("{v.len()}")',
    }
    printed = {"branch": "", "loop_left": f"{OLD}\n", "assigned_again": f"{OLD}\n", "returned": "",
               "assigned_by_call": f"{NEW}\n", "length_only": "2\n",
               "assigned_on_every_way": f"{NEW}\n", "copied_and_not_read": "", "task_that_captured_ended": ""}
    for e, tail in ends.items():
        lines = ["val go = Channel[Int](1)",
                 'val t = spawn("a") { val x = go.recv()  change()  return 1 }',
                 "var hs: [Task[Int]] = []", "hs.push(t.take())", "var r = 0",
                 ("var" if e.startswith("assigned") else "val") + " v = gl.view()", tail, 'println("{r} {gl[0]}")']
        yield (f"end__{e}__runs", HEAD + '''func first(v: View[String]) -> Int {
    for i in range(3) { if v[0].len() > 5 { return i } }
    return 9
}
func point(var v: View[String], l: [String]) { v = l.view() }
func either(var v: View[String], l: [String], n: Int) { if n > 0 { point(v, l) } else { either(v, l, 1) } }
func change() { gl = [name(7)] }
''' + "func main() {\n" + "\n".join("    " + x for x in lines) + "\n}\n", f"{printed[e]}1 {NEW}\n")


    # A pop takes the last element: a view of the ones before it reads on,
    # also when another view that starts where it does has reached further.
    for e, take, tail in (
            ("view_of_the_first", "gl.view().slice(0, 1)", ""),
            ("longer_view_done", "gl.view()", 'val w = v.slice(0, 1)  println("{v[1]}")')):
        lines = ["val go = Channel[Int](1)", 'val t = spawn("a") { val x = go.recv()  change()  return 1 }',
                 "var hs: [Task[Int]] = []", "hs.push(t.take())", f"val v = {take}", tail, "go.send(1)",
                 "val r = await hs.pop()", f'println("{{{"w" if tail else "v"}[0]}} {{r}}")']
        yield (f"other_element__{e}__runs", HEAD + "func change() { val gone = gl.pop() }\nfunc main() {\n"
               + "\n".join("    " + x for x in lines if x) + "\n}\n",
               ("name number 2 long enough for the heap\n" if tail else "") + f"{OLD} 1\n")


STOP = "iron: value changed while a view of it is in use"
KEPT = "iron: list changed while a pointer to one of its elements is in use"


def run(cmd, cwd, limit):
    try:
        p = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           errors="replace", timeout=limit)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return "time limit", "", ""


def check(ironc, work, valgrind, cell):
    name, text, want = cell
    with open(os.path.join(work, name + ".iron"), "w") as f:
        f.write(text)
    rc, out, err = run([ironc, "build", name + ".iron", "-o", "./" + name], work, 180)
    if rc != 0:
        return f"{name}: does not build ({rc})\n{(out + err)[:1500]}"
    cmd = (["valgrind", "-q", "--error-exitcode=99"] if valgrind else []) + ["./" + name]
    rc, out, err = run(cmd, work, 180)
    for ext in ("", ".iron"):
        os.remove(os.path.join(work, name + ext))
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return f"{name}: a memory error\n{err[:1500]}"
    if want is None:
        if rc in (0, 99, "time limit") or (STOP not in err and KEPT not in err):
            return f"{name}: not stopped at the change ({rc})\n{out}{err[:1500]}"
        return None
    if rc != 0 or out != want:
        return f"{name}: exit {rc}, printed {out!r}, expected {want!r}\n{err[:1500]}"
    return None


def main():
    args = sys.argv[1:]
    ironc = os.path.abspath(args[0])
    jobs, only, part, valgrind = 4, "", (1, 1), True
    i = 1
    while i < len(args):
        if args[i] == "--jobs": i += 1; jobs = int(args[i])
        elif args[i] == "--only": i += 1; only = args[i]
        elif args[i] == "--part": i += 1; part = tuple(int(x) for x in args[i].split("/"))
        elif args[i] == "--no-valgrind": valgrind = False
        else: sys.exit(__doc__)
        i += 1
    if valgrind and not shutil.which("valgrind"):
        print("view_task_pins SKIPPED (no valgrind)")
        return
    todo = [c for k, c in enumerate(c for c in cells() if only in c[0]) if k % part[1] == part[0] - 1]
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(jobs) as pool:
        failed = [r for r in pool.map(lambda c: check(ironc, work, valgrind, c), todo) if r]
    for f in failed:
        print(f)
    stops = sum(c[2] is None for c in todo)
    print(f"view_task_pins: {len(todo)} programs, {stops} stop, {len(todo) - stops} run, {len(failed)} failed")
    sys.exit(1 if failed or not todo else 0)


if __name__ == "__main__":
    main()
