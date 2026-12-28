#!/usr/bin/env python3
"""A task whose captures or locals end runs their `drop` blocks on its own
thread, and a block changes what the starter holds a view of (#3182).

No expression of the program names the change: the task was started by a
function that returned its handle, and what it holds ends when it does. The
pin of #3004 (matrix.py) is held by the view, so it does not matter that the
change is made by a `drop` block. Every cell is a program that a default
check accepts, ordered by channels:

  holds    what the task has whose end runs the block (a capture, a local, a
           temporary, a part of one)
  source   what the view is of and how the block ends it (SOURCES of matrix.py)
  through  how the block reaches the change (a function value, an interface,
           the block of another value, ...)
  route    how the handle gets from the starter to the `await`
  library  the task is started by a library: the program has no `spawn`

and `stop`, `other`, `early` and `late` are those of matrix.py. No cell makes
an invalid read or write.

Usage: drops.py BUILD_DIR [--jobs N] [--only TEXT] [--part K/N] [--no-valgrind]
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

import matrix

# A panic in a `drop` block is reported as one, with the message as its cause.
matrix.STOP = "value changed while a view of it is in use"

HEAD = matrix.HEAD + '''val go = Channel[Int](1)
interface Named { readonly func id() -> Int }
object D impl Named {
    var n: Int
    init() { self.n = 0 }
    readonly func id() -> Int { return self.n }
    drop { change() }
}
object Holder { var d: shared D  init(d: shared D) { self.d = d } }
object Big[T] { var d: T  init(d: T) { self.d = d } }
enum Choice { One(shared D), None }
nocopy object Sole { var n: Int  init() { self.n = 0 }  drop { change() } }
func made() -> D { return D() }
func eat(d: D) -> Int { return d.n }
'''
WAIT = "val x = go.recv()"
# the statements of the starter before the `spawn`, and the block
HOLDS = {
    "shared": ("val h = shared D()", f"{WAIT}  return h.n + 1"),
    "optional": ("val h: shared D? = shared D()", f"{WAIT}  if h != null {{ return 1 }}  return 0"),
    "field": ("val h = Holder(shared D())", f"{WAIT}  return h.d.n + 1"),
    "generic": ("val h = Big[shared D](shared D())", f"{WAIT}  return h.d.n + 1"),
    "enum": ("val h = Choice.One(shared D())",
             f"{WAIT}  return match h {{ Choice.One(d) -> d.n + 1  Choice.None -> 0 }}"),
    "closure": ("val k = shared D()  val h = func() -> Int { return k.n }", f"{WAIT}  return h() + 1"),
    "nested_task": ("val h = shared D()",
                    f'val u = spawn("u") {{ {WAIT}  return h.n }}  val q = await u  return q + 1'),
    "local": ("", f"val d = D()  {WAIT}  return d.n + 1"),
    "local_interface": ("", f"val d: Named = D()  {WAIT}  return d.id() + 1"),
    "local_list": ("", f"val d = [D()]  {WAIT}  return d.len()"),
    "local_popped": ("", f"var l = [D()]  {WAIT}  val e = l.pop()  return 1"),
    "local_nocopy": ("", f"val d = Sole()  {WAIT}  return d.n + 1"),
    "local_heap": ("", f"val d = heap D()  {WAIT}  free d  return 1"),
    "handle_set_to_null": ("val h = shared D()", f"{WAIT}  var o: shared D? = h  o = null  return 1"),
    "returned_early": ("", f"val d = D()  {WAIT}  if x == 1 {{ return 1 }}  return d.n + 2"),
    "temporary": ("", f"{WAIT}  val q = made().n  return 1"),
    "argument": ("", f"{WAIT}  return eat(D()) + 1"),
}
# more declarations, and what `change` does; CHANGE: the change of the source
THROUGH = {
    "function_value": ("func ch() { CHANGE }\nvar act: func() -> Void = ch\n", "act()"),
    "interface": ('''interface Act { readonly func act() }
object Quiet impl Act { val n: Int  readonly func act() { } }
object Loud impl Act { val n: Int  readonly func act() { CHANGE } }
var acts: [Act] = [Quiet(1), Loud(2)]
''', "for a in acts { a.act() }"),
    "drop_of_a_global_optional": ('''object In { var n: Int  init() { self.n = 0 }  drop { CHANGE } }
var slot: In? = In()
''', "slot = null"),
    "drop_of_a_global_list": ('''object In { var n: Int  init() { self.n = 0 }  drop { CHANGE } }
var ins: [In] = [In()]
''', "ins.clear()"),
}
# what the function that has the view does with the starter's handle
ROUTES = {
    "named": ("val t = start()", "val r = await t"),
    "method": ("val m = Maker(1)  val t = m.start()", "val r = await t"),
    "interface": ("val m: Makes = Maker(1)  val t = m.start()", "val r = await t"),
    "lambda": ("val f = func() -> Task[Int] { return start() }  val t = f()", "val r = await t"),
    "function_value": ("val f = start  val t = f()", "val r = await t"),
    "deeper": ("val t = deep(3)", "val r = await t"),
    "field": ("var s = start()  val j = Job(s)", "val r = await j.t"),
    "list": ("var hs = [start()]", "val r = await hs.pop()"),
    "optional": ("var o: Task[Int]? = start()", "var r = 0  if o != null { r = await o }"),
    "given": ("var t = start()", "val r = finish(t)"),
}
AFTER = '''interface Makes { readonly func start() -> Task[Int] }
object Maker impl Makes { val n: Int  readonly func start() -> Task[Int] { return start() } }
func deep(n: Int) -> Task[Int] {
    if n == 0 { return start() }
    return deep(n - 1)
}
func finish(var t: Task[Int]) -> Int { return await t }
'''


def lines(*text):
    return "".join(f"    {t}\n" for t in text if t)


def program(source, what, holds="shared", through=None, route="named"):
    take, read, change, old, new = matrix.SOURCES[source]
    if what == "other":
        change = matrix.OTHER
    before, block = HOLDS[holds]
    text = HEAD
    if through:
        more, body = THROUGH[through]
        text += more.replace("CHANGE", change) + f"func change() {{ {body} }}\n"
    else:
        text += f"func change() {{ {change} }}\n"
    text += ("func start() -> Task[Int] {\n" + lines(before, f'val t = spawn("a") {{ {block} }}', "return t.take()")
             + "}\n" + AFTER)
    start, wait = ROUTES[route]
    view, send, show = f"val v = {take}", "go.send(1)", f'println("{{{read}}} {{r}}")'
    if what == "early":
        body, want = (view, f'println("{{{read}}}")', send, wait, 'println("{r}")'), f"{old}\n1\n"
    elif what == "late":
        body, want = (send, wait, view, show), f"{new} 1\n"
    else:
        body, want = (view, send, wait, show), None if what == "stop" else f"{old} 1\n"
    return text + "func main() {\n" + lines(start, *body) + "}\n", want


def cells():
    all_whats = ("stop", "other", "early", "late")
    for h in HOLDS:
        for s in ("text", "list_grown", "object"):
            for what in all_whats if s == "text" else ("stop",):
                yield (f"{h}__holds__{s}__{what}", *program(s, what, holds=h))
    for s in matrix.SOURCES:
        for h in ("shared", "local"):
            for what in ("stop", "late"):
                yield (f"{s}__source__{h}__{what}", *program(s, what, holds=h))
    for t in THROUGH:
        for s in ("text", "list_replaced"):
            for what in all_whats if s == "text" else ("stop", "other"):
                yield (f"{t}__through__{s}__{what}", *program(s, what, through=t))
    for r in ROUTES:
        for s in ("text", "list_replaced"):
            for what in all_whats if s == "text" else ("stop", "other"):
                yield (f"{r}__route__{s}__{what}", *program(s, what, route=r))
    # The handle is not awaited: it has ended before the view is taken, and
    # the block answers over a channel.
    for what in ("stop", "other"):
        change = matrix.OTHER if what == "other" else "gl = [name(7)]"
        yield (f"never_awaited__{what}", HEAD + f'''val done = Channel[Int](1)
func change() {{ {change}  done.send(1) }}
func start() {{
    val h = shared D()
    val t = spawn("a") {{ {WAIT}  println("{{h.n}}") }}
}}
func main() {{
    start()
    val v = gl.view()
    go.send(1)
    val r = done.recv()
    println("{{v[0]}} {{r}}")
}}
''', None if what == "stop" else f"0\n{matrix.OLD} 1\n")
    # The view is of a list behind a handle, in a method of its object.
    for what in ("stop", "other"):
        change = matrix.OTHER if what == "other" else "shelf.items = [name(7)]"
        yield (f"behind_a_handle__{what}", HEAD + f'''object Shelf {{
    var items: [String]
    init() {{ self.items = [name(1)] }}
    func hold(var t: Task[Int]) {{
        val v = self.items.view()
        go.send(1)
        val r = await t
        println("{{v[0]}} {{r}}")
    }}
}}
val shelf = shared Shelf()
func change() {{ {change} }}
func start() -> Task[Int] {{
    val h = shared D()
    val t = spawn("a") {{ {WAIT}  return h.n + 1 }}
    return t.take()
}}
func main() {{
    var t = start()
    shelf.hold(t)
}}
''', None if what == "stop" else f"{matrix.OLD} 1\n")


LIB = '''pub object Guard {
    val f: threadsafe func() -> Void
    init(f: threadsafe func() -> Void) { self.f = f }
    drop { self.f() }
}
pub func begin(wait: threadsafe func() -> Void, f: threadsafe func() -> Void) -> Task[Int] {
    val g = shared Guard(f)
    val t = spawn("library") {
        wait()
        val k = g
        return 1
    }
    return t.take()
}
pub func later(f: threadsafe func() -> Int) -> Task[Int] {
    val t = spawn("library") { return f() }
    return t.take()
}
'''
APP = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
val go = Channel[Int](1)
var gl: [String] = [name(1), name(2)]
var twin: [String] = [name(1)]
func wait() { val x = go.recv() }
func change() { CHANGED = [name(7)] }
object D { var n: Int  init() { self.n = 0 }  drop { change() } }
func work() -> Int {
    val d = D()
    wait()
    return d.n + 1
}
func main() {
    val t = START
    val v = gl.view()
    go.send(1)
    val r = await t
    println("{v[0]} {r}")
}
'''
STARTS = {"block_of_the_library": "begin(wait, change)", "block_of_the_program": "later(work)"}


def library(build, work, valgrind, only):
    """The library is built with `iron build`, the programs against its stub."""
    todo = [(f"library__{s}__{what}", s, what) for s in STARTS for what in ("stop", "other")]
    todo = [c for c in todo if only in c[0]]
    if not todo:
        return [], []
    os.mkdir(os.path.join(work, "src"))
    with open(os.path.join(work, "iron.toml"), "w") as f:
        f.write('[package]\nname = "drops-lib"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(work, "src", "lib.iron"), "w") as f:
        f.write(LIB)
    env = dict(os.environ, PATH=build + os.pathsep + os.environ["PATH"])
    p = subprocess.run([os.path.join(build, "iron"), "build", "--borrow-check=off"], cwd=work, env=env, stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, errors="replace", timeout=300)
    path = os.path.join(work, "target", "drops-lib.iron-stub")
    if p.returncode or not os.path.exists(path):
        return todo, [f"the library does not build\n{p.stdout}{p.stderr}"]
    stub = open(path).read()
    failed = []
    for name, start, what in todo:
        app = APP.replace("START", STARTS[start]).replace("CHANGED", "gl" if what == "stop" else "twin")
        with open(os.path.join(work, name + ".iron"), "w") as f:
            f.write(f'-- @file: "drops-lib.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n'
                    f'{stub}-- @file: "app.iron" @line: 1\n{app}')
        rc, out, err = matrix.run([os.path.join(build, "ironc"), "build", "--borrow-check=off", "--packed-source", name + ".iron",
                                   "-L" + os.path.join(work, "target"), "-ldrops-lib", "-o", "./" + name], work, 180)
        if rc != 0:
            failed.append(f"{name}: does not build ({rc})\n{(out + err)[:1500]}")
            continue
        rc, out, err = matrix.run((["valgrind", "-q"] if valgrind else []) + ["./" + name], work, 180)
        right = (rc not in (0, "time limit") and matrix.STOP in err) if what == "stop" else \
                (rc == 0 and out == f"{matrix.OLD} 1\n")
        if not right or re.search(r"Invalid (read|write)", err):
            failed.append(f"{name}: exit {rc}, printed {out!r}\n{err[:1500]}")
    return todo, failed


def main():
    args = sys.argv[1:]
    build = os.path.abspath(args[0])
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
        print("view_task_pins drops SKIPPED (no valgrind)")
        return
    ironc = os.path.join(build, "ironc")
    todo = [c for k, c in enumerate(c for c in cells() if only in c[0]) if k % part[1] == part[0] - 1]
    with tempfile.TemporaryDirectory() as work, tempfile.TemporaryDirectory() as lib, \
            ThreadPoolExecutor(jobs) as pool:
        beside = pool.submit(library, build, lib, valgrind, only) if part[0] == 1 else None
        failed = [r for r in pool.map(lambda c: matrix.check(ironc, work, valgrind, c), todo) if r]
        linked, bad = beside.result() if beside else ([], [])
    failed += bad
    for f in failed:
        print(f)
    stops = sum(c[2] is None for c in todo) + sum(c[2] == "stop" for c in linked)
    n = len(todo) + len(linked)
    print(f"view_task_pins drops: {n} programs, {stops} stop, {n - stops} run, {len(failed)} failed")
    sys.exit(1 if failed or not n else 0)


if __name__ == "__main__":
    main()
