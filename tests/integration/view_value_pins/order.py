#!/usr/bin/env python3
"""A lambda that reads a view and a function that changes what it reads, both
given to one helper (#3139, #2963).

The view is pinned over the call only when the helper may run the reader
after something changed. Each helper is one order of running the two; a
helper that reads first and changes afterwards runs to its end, one that may
read after the change stops at it. No program makes an invalid read.

Usage: order.py IRONC [--jobs N] [--only TEXT] [--release]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var gl: [String] = [name(1), name(2)]
var yes = true
func change_global() { for i in range(80) { gl.push(name(i)) } }
func first(a: func() -> Void, b: func() -> Void) {
    a()
    b()
}
func second(a: func() -> Void, b: func() -> Void) {
    b()
    a()
}
func run(a: func() -> Void) { a() }
func around(a: func() -> Void, b: func() -> Void) {
    a()
    b()
    a()
}
'''

# name: (the body of the helper, given the reader `a` and the change `b`,
#        how often the reader prints, whether the change stops)
HELPERS = {
    "read_first": ("a()\n    b()", 1, False),
    "handed_on": ("first(a, b)", 1, False),
    "handed_each": ("run(a)\n    b()", 1, False),
    "handed_swapped": ("second(b, a)", 1, False),
    "one_arm": ("if yes {\n        a()\n    } else {\n        b()\n    }", 1, False),
    "early_end": ("if yes {\n        a()\n        return\n    }\n    b()", 1, False),
    "never_changed": ("a()", 1, False),
    "change_first": ("b()\n    a()", 0, True),
    "around": ("a()\n    b()\n    a()", 1, True),
    "in_loop": ("for i in range(2) {\n        a()\n        b()\n    }", 1, True),
    "in_while": ("var i = 0\n    while i < 2 {\n        if i == 1 { a() } else { b() }\n        i += 1\n    }", 0, True),
    "maybe_changed": ("if yes { b() }\n    a()", 0, True),
    "deferred": ("defer a()\n    b()", 0, True),
    "handed_late": ("second(a, b)", 0, True),
    "handed_again": ("run(a)\n    b()\n    run(a)", 1, True),
    "handed_around": ("around(a, b)", 1, True),
}


def programs():
    for h, (body, prints, stops) in HELPERS.items():
        for source in ("local", "global", "variable"):
            for kind in ("function", "method"):
                text = HEAD
                params = "a: func() -> Void, b: func() -> Void"
                if kind == "function":
                    text += "func helper(%s) {\n    %s\n}\n" % (params, body)
                    call = "helper"
                else:
                    text += ("object Runs {\n    val n: Int\n    init() { self.n = 1 }\n"
                             "    readonly func go(%s) {\n    %s\n    }\n}\n" % (params, body))
                    call = "r.go"
                text += "func main() {\n"
                if kind == "method":
                    text += "    val r = Runs()\n"
                view = "v"
                if source == "variable":
                    # A `var` that the lambda shares: it lies in a cell of its own.
                    text += "    var xs: [String] = [name(1), name(2)]\n    var w = gl.view()\n    w = xs.view()\n"
                    change, view = "func() { xs = [name(3)] }", "w"
                elif source == "local":
                    text += "    var xs: [String] = [name(1), name(2)]\n    val v = xs.view()\n"
                    change = "func() { xs = [name(3)] }"
                else:
                    text += "    val v = gl.view()\n"
                    change = "change_global"
                text += "    %s(func() { println(%s[0]) }, %s)\n    println(\"end\")\n}\n" % (call, view, change)
                yield f"{h}/{source}/{kind}", text, prints, stops

    # The change is made while the argument after the lambda is worked out:
    # the lambda has captured the view by then and is run later.
    for how, call, stops in (("argument", "first(func() { println(v[0]) }, g())", True),
                             ("argument_ahead", "second(g(), func() { println(v[0]) })", True),
                             ("argument_quiet", "first(func() { println(v[0]) }, g())", False)):
        text = HEAD + "func nothing() { return }\n"
        text += "func make() -> func() -> Void {\n    %s\n    return nothing\n}\n" % (
            "yes = false" if not stops else "change_global()")
        text += "func hold(v: View[String], g: func() -> func() -> Void) {\n    %s\n}\n" % call
        text += "func give(g: func() -> func() -> Void) { hold(gl.view(), g) }\n"
        text += ("func main() {\n    val hs: [func(func() -> func() -> Void) -> Void] = [give]\n"
                 "    hs[0](make)\n    println(\"end\")\n}\n")
        yield how, text, 0 if stops else 1, stops



def run_cell(ironc, flags, work, item):
    key, text, prints, stops = item
    name = key.replace("/", "_")
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    p = subprocess.run([ironc, "build", "--borrow-check=off", *flags, path, "-o", name + ".bin"], cwd=work,
                       env=dict(os.environ, IRON_OFFLINE="1"),
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode != 0:
        return key, "does not build:\n" + p.stdout.decode(errors="replace")
    binary = os.path.join(work, name + ".bin")
    p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", binary], cwd=work,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    os.unlink(binary)
    err, lines = p.stderr.decode(errors="replace"), p.stdout.decode(errors="replace").splitlines()
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return key, "a memory error:\n" + err
    want = ["name number 1 long enough for the heap"] * prints + ([] if stops else ["end"])
    stopped = "value changed while a view of it is in use" in err
    if stopped != stops or lines != want or (p.returncode == 0) == stops:
        return key, f"exit {p.returncode}, stopped {stopped}, printed {lines}, expected {want}\n{err}"
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {"--jobs": "4", "--only": ""}
    flags, rest = [], argv[2:]
    while rest:
        a = rest.pop(0)
        if a in opt:
            opt[a] = rest.pop(0)
        elif a == "--release":
            flags = ["--release"]
        else:
            sys.exit("unknown argument: " + a)
    if subprocess.run(["sh", "-c", "command -v valgrind"], stdout=subprocess.DEVNULL).returncode:
        print("view_value_pins_order SKIPPED (no valgrind)")
        return 0
    todo = [c for c in programs() if opt["--only"] in c[0]]
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt["--jobs"])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, flags, work, c), todo):
            if why:
                bad += 1
                print(f"FAIL {key}: {why}")
    print(f"view_value_pins_order: {len(todo)} programs, {sum(c[3] for c in todo)} that must stop, {bad} failed")
    return 1 if bad or not todo else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
