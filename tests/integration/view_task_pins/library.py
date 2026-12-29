#!/usr/bin/env python3
"""A task that a function of a library starts and that runs a function of the
program (#3004): the program itself has no `spawn`, and its views are pinned
all the same. The library is built with `iron build` and the program against
its stub. In such a program a function pins the views it is given itself, up to
its last read of them, and the caller does not hold them over the call.

Usage: library.py BUILD_DIR
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

LIB = '''pub func later(f: threadsafe func() -> Int) -> Task[Int] {
    val t = spawn("library") { return f() }
    return t.take()
}
pub func reads_after(v: View[String], wait: func() -> Void) {
    wait()
    println(v[0])
}
pub func reads_before(v: View[String], wait: func() -> Void) {
    println(v[0])
    wait()
}
'''
APP = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
val go = Channel[Int](1)
val done = Channel[Int](1)
var gl: [String] = [name(1), name(2)]
var twin: [String] = [name(1)]
func change() -> Int {
    val x = go.recv()
    CHANGED = [name(7)]
    done.send(1)
    return 1
}
func let_run() {
    go.send(1)
    val x = done.recv()
}
func after(v: View[String]) {
    let_run()
    println(v[0])
}
func before(v: View[String]) {
    println(v[0])
    let_run()
}
func deeper(v: View[String]) { after(v) }
func twice(v: View[String]) {
    before(v)
    println(v[0])
}
func in_loop(v: View[String]) {
    for x in v {
        let_run_once()
        println(x)
    }
}
var ran = false
func let_run_once() {
    if ran { return }
    ran = true
    let_run()
}
func part(v: View[String]) {
    val w = v.slice(0, 1)
    let_run()
    println(w[0])
}
func both(v: View[String], w: View[String]) {
    println(w[0])
    let_run()
    println(v[0])
}
func moved(var v: View[String]) {
    let_run()
    println(v[0])
}
func branch_waits(v: View[String], c: Bool) {
    if c { let_run() }
    println(v[0])
}
func brief(v: View[String], c: Bool) -> Int {
    if v.len() == 0 { return 0 }
    if c { return v[0].len() }
    return v[0].len() + 1
}
func some(v: View[String]) -> View[String] {
    println(v[0])
    return v
}
interface Reader { func read(v: View[String]) }
object After impl Reader {
    val n: Int
    func read(v: View[String]) { after(v) }
}
object Before impl Reader {
    val n: Int
    func read(v: View[String]) { before(v) }
}
func pick(i: Int) -> Reader {
    if i == 0 { return After(1) }
    return Before(1)
}
func main() {
    var hs: [Task[Int]] = []
    hs.push(later(change))
    BODY
    val r = await hs.pop()
}
'''
# What `main` does, and whether it stops when the task changes `gl`. When it
# changes `twin` every one of them runs.
BODIES = {
    "held": ("val v = gl.view()\n    let_run()\n    println(v[0])", True),
    "after": ("after(gl.view())", True),
    "after_held": ("val v = gl.view()\n    after(v)", True),
    "after_value": ("var f = after\n    f(gl.view())", True),
    "deeper": ("deeper(gl.view())", True),
    "twice": ("twice(gl.view())", True),
    "before": ("before(gl.view())", False),
    "before_held": ("val v = gl.view()\n    before(v)", False),
    "before_value": ("var f = before\n    f(gl.view())", False),
    "before_read_again": ("val v = gl.view()\n    before(v)\n    println(v[0])", True),
    "in_loop": ("in_loop(gl.view())", True),
    "part": ("part(gl.view())", True),
    "both": ("both(gl.view(), gl.view())", True),
    "both_same": ("val v = gl.view()\n    both(v, v)", True),
    "moved": ("var v = gl.view()\n    moved(v)", True),
    "returned": ("val v = some(gl.view())\n    let_run()\n    println(v[0])", True),
    "lambda_after": ("val f = func(v: View[String]) -> Void {\n        let_run()\n        println(v[0])\n"
                     "    }\n    f(gl.view())", True),
    "lambda_before": ("val f = func(v: View[String]) -> Void {\n        println(v[0])\n        let_run()\n"
                      "    }\n    f(gl.view())", False),
    "interface_after": ("var r0 = pick(0)\n    r0.read(gl.view())", True),
    "interface_before": ("var r0 = pick(1)\n    r0.read(gl.view())", False),
    "branch_waits": ("branch_waits(gl.view(), true)", True),
    "brief": ("println(\"{brief(gl.view(), true)}\")\n    let_run()\n    println(name(1))", False),
    "brief_read_again": ("val v = gl.view()\n    println(\"{brief(v, true)}\")\n    let_run()\n    println(v[0])", True),
    "library_after": ("reads_after(gl.view(), let_run)", True),
    "library_before": ("reads_before(gl.view(), let_run)", False),
}
STOP = "iron: value changed while a view of it is in use"


def run(cmd, **kw):
    return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True, errors="replace", timeout=300, **kw)


def main():
    build = os.path.abspath(sys.argv[1])
    valgrind = shutil.which("valgrind")
    with tempfile.TemporaryDirectory(prefix="iron-view-task-") as work:
        os.mkdir(os.path.join(work, "src"))
        with open(os.path.join(work, "iron.toml"), "w") as f:
            f.write('[package]\nname = "tasks-lib"\nversion = "0.1.0"\ntype = "lib"\n')
        with open(os.path.join(work, "src", "lib.iron"), "w") as f:
            f.write(LIB)
        p = run([os.path.join(build, "iron"), "build", "--borrow-check=off"], cwd=work,
                env=dict(os.environ, PATH=build + os.pathsep + os.environ["PATH"]))
        path = os.path.join(work, "target", "tasks-lib.iron-stub")
        if p.returncode or not os.path.exists(path):
            sys.exit(f"FAIL: the library does not build\n{p.stdout}")
        stub = open(path).read()

        def one(case):
            name, changed = case
            body, stops = BODIES[name]
            stops = stops and changed == "gl"
            exe = os.path.join(work, f"{name}_{changed}")
            app = APP.replace("CHANGED", changed).replace("BODY", body)
            with open(exe + ".iron", "w") as f:
                f.write(f'-- @file: "tasks-lib.iron-stub" @line: 1 @lines: {stub.count(chr(10))}\n'
                        f'{stub}-- @file: "app.iron" @line: 1\n{app}')
            b = run([os.path.join(build, "ironc"), "build", "--no-borrow-check", "--packed-source", exe + ".iron",
                     "-L" + os.path.join(work, "target"), "-ltasks-lib", "-o", exe], cwd=work)
            if b.returncode:
                return f"FAIL: {name} {changed} does not build\n{b.stdout[-1500:]}"
            r = run(["sh", "-c", 'ulimit -c 0; exec "$@"', "sh"] + ([valgrind, "-q"] if valgrind else []) + [exe],
                    cwd=work)
            if re.search(r"Invalid (read|write)", r.stdout) or (STOP in r.stdout) != stops or \
                    (r.returncode == 0) == stops or \
                    (not stops and "name number 1 long enough" not in r.stdout):
                return f"FAIL {name} {changed}: exit {r.returncode}\n{r.stdout[:1500]}"
            return None

        cases = [(name, changed) for name in BODIES for changed in ("gl", "twin")]
        with ThreadPoolExecutor(4) as pool:
            bad = [b for b in pool.map(one, cases) if b]
    if bad:
        sys.exit("\n".join(bad))
    print(f"view_task_pins library OK ({len(cases)} programs)")


if __name__ == "__main__":
    main()
