#!/usr/bin/env python3
"""A view held across a call that runs a function value (#2963).

What the function behind a function value changes, and which function holds
the view, no call names: the borrow checker reports it (E0377) and a default
build does not, so the generated code pins what the view reads for as long
as the call runs (iron_lir_pin_views_over_calls). Every cell is a program a
default check accepts:

  source   what the view is of
  route    how the function that holds the view comes to run the value
  change   what the function value does
  holder   a variable, a parameter, or a parameter that a lambda captured

A change that moves or frees what the view reads, or takes one of its
elements out of its place, stops the
program before the view is read again; any other leaves it running with the
right output. No cell makes an invalid read or write.

Usage: matrix.py IRONC [--jobs N] [--only TEXT] [--part K/N] [--release] [--all]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Row {
    var items: [String]
    var cells: [Int; 3]
    var label: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.cells = [i, i + 1, i + 2]
        self.label = name(i + 7)
    }
}
object Runner {
    var f: func() -> Void
    init(f: func() -> Void) { self.f = f }
    func go() { self.f() }
}
interface Goes { func go() -> Void }
object GoesWith impl Goes {
    val f: func() -> Void
    func go() -> Void { self.f() }
}
var xs: [String] = [name(1), name(2)]
var rows: [Row] = [Row(10), Row(20)]
var ns: [Int] = [100, 101, 102, 103]
var text: String = name(5)
var sb: StringBuilder = StringBuilder()
val book: shared Row = shared Row(30)
var other: [String] = []
var count = 0
func run(g: func() -> Void) { g() }
func twice(g: func() -> Void) {
    g()
    g()
}
func run_twice_removed(g: func() -> Void) { run(g) }
func tick() { count += 1 }
func grow_other() { for i in range(60) { other.push(name(i)) } }
'''

# name: (type of the view, how the view is made, how it is read, what it prints,
#        {change: (body, stops)})
GROW = "for i in range(80) {{ {0}.push(name(i)) }}"
SOURCES = {
    "list": ("View[String]", "xs.view()", "v[0]", "name number 1 long enough for the heap", {
        "grow": (GROW.format("xs"), True),
        "clear": ("xs.clear()", True),
        "replace": ("xs = [name(8)]", True),
        "pop": ("val p = xs.pop()", True),
        "element": ("xs[1] = name(9)", False),
    }),
    "slice": ("View[String]", "xs.view().slice(1, 2)", "v[0]", "name number 2 long enough for the heap", {
        "grow": (GROW.format("xs"), True),
        # The buffer stays: what moves or takes an element the slice reads
        # stops, what is behind or before all of them does not.
        "clear": ("xs.clear()", True),
        "pop": ("val p = xs.pop()", True),
        "remove_before": ("val p = xs.remove(0)", True),
        "insert_before": ("val p = xs.pop() xs.insert(0, p)", True),
        "replace": ("xs = [name(8)]", True),
        "element": ("xs[0] = name(9)", False),
    }),
    "numbers": ("View[Int]", "ns.view().slice(1, 3)", "v[1]", "102", {
        "clear": ("ns.clear()", True),
        "remove_before": ("val p = ns.remove(0)", True),
        "pop_behind": ("val p = ns.pop()", False),
        "push_in_place": ("val p = ns.pop() ns.push(7)", False),
    }),
    "inner": ("View[String]", "rows[0].items.view()", "v[1]", "name number 11 long enough for the heap", {
        "grow": (GROW.format("rows[0].items"), True),
        "replace": ("rows[0] = Row(40)", True),
        "clear_outer": ("rows.clear()", True),
        # The buffer of the inner list stays where it is.
        "grow_outer": ("for i in range(20) { rows.push(Row(i)) }", False),
    }),
    "cells": ("View[Int]", "rows[0].cells.view()", "v[1]", "11", {
        "grow_outer": ("for i in range(20) { rows.push(Row(i)) }", True),
        "replace_outer": ("rows = [Row(50)]", True),
        "element": ("rows[0].cells[0] = 4", False),
    }),
    "text": ("View[UInt8]", "text.bytes()", "v.to_string()", "name number 5 long enough for the heap", {
        "replace": ("text = name(6)", True),
    }),
    "label": ("View[UInt8]", "rows[0].label.bytes().slice(5, 11)", "v.to_string()", "number", {
        "replace": ("rows[0].label = name(6)", True),
        "clear_outer": ("rows.clear()", True),
        "grow_outer": ("for i in range(20) { rows.push(Row(i)) }", False),
    }),
    "builder": ("View[UInt8]", "sb.bytes()", "v.to_string()", "a text that a builder holds", {
        "grow": ("for i in range(80) { sb.push_str(name(i)) }", True),
        "replace": ("sb = StringBuilder()", True),
    }),
    "handle_list": ("View[String]", "b.items.view()", "v[0]", "name number 30 long enough for the heap", {
        "grow": (GROW.format("book.items"), True),
        "replace": ("book.items = [name(8)]", True),
        "element": ("book.items[1] = name(9)", False),
    }),
    "handle_slice": ("View[String]", "b.items.view().slice(1, 2)", "v[0]", "name number 31 long enough for the heap", {
        "grow": (GROW.format("book.items"), True),
        "clear": ("book.items.clear()", True),
    }),
    "handle_text": ("View[UInt8]", "b.label.bytes()", "v.to_string()", "name number 37 long enough for the heap", {
        "replace": ("book.label = name(6)", True),
        "other_field": ("book.items = []", False),
    }),
}
NEUTRAL = {"tick": ("tick()", False), "grow_other": ("grow_other()", False)}

ROUTES = {
    "called": "f()",
    "handed": "run(f)",
    "handed_on": "run_twice_removed(f)",
    "field": "var r = Runner(f)\n    r.go()",
    "interface": "var r: Goes = GoesWith(f)\n    r.go()",
    "lambda": "val k = func() { f() }\n    k()",
    "stored": "val fs: [func() -> Void] = [f]\n    fs[0]()",
    "stage": "val one = [1]\n    one.forEach(func(i: Int) { f() })",
    "loop": "for i in range(2) { if i == 1 { f() } }",
}


# A view of a global under a value read out of storage is an error of every
# build (#2840): the function that holds it runs what it is given.
STORED = ("field", "interface", "stored")


def cells(whole):
    for s, (vtype, make, read, out, changes) in SOURCES.items():
        for c, (body, stops) in list(changes.items()) + list(NEUTRAL.items()):
            for r, how in ROUTES.items():
                behind = s.startswith("handle")
                if r in STORED and not behind:
                    continue
                # The view as a variable of the function and as its parameter.
                # (A view behind a handle is only ever an operand: E0370.)
                # `captured`: a lambda captured it, and is run a second time
                # after the change.
                for h in ("local", "param", "captured") if not behind else ("param", "captured"):
                    # Without --all: every change by one route for each way to
                    # hold the view, and every route with one change that
                    # stops and one that does not.
                    first = r == ("handed" if h == "param" else "called") and (
                        h != "captured" or c in (next(iter(changes)), "tick"))
                    if not whole and not first and not (
                            c in (next(iter(changes)), "tick") and (h == "param" and behind or h == "local" and s in ("list", "text"))):
                        continue
                    yield f"{s}/{c}/{r}/{h}", (vtype, make, read, out, body, stops, how, h)


def program(cell):
    vtype, make, read, out, body, stops, how, h = cell
    shown = read if vtype == "View[String]" else "{%s}" % read if vtype == "View[Int]" else read
    if vtype == "View[Int]":
        shown = '"%s"' % shown
    text = HEAD + "func change() { %s }\n" % body
    if h == "local":
        text += "func hold(f: func() -> Void) {\n    val v = %s\n" % make
    else:
        text += "func hold(v: %s, f: func() -> Void) {\n" % vtype
    if h == "captured":
        text += "    twice(func() {\n    println(%s)\n    %s\n    })\n}\n" % (shown, how)
    else:
        text += "    println(%s)\n    %s\n    println(%s)\n}\n" % (shown, how, shown)
    behind = make.startswith("b.")
    takes, gives = ("shared Row, ", "book, ") if behind else ("", "")
    if h != "local":
        text += "func give(%sf: func() -> Void) { hold(%s, f) }\n" % ("b: shared Row, " if behind else "", make)
    text += "func main() {\n    sb.push_str(\"a text that a builder holds\")\n"
    text += "    val hs: [func(%sfunc() -> Void) -> Void] = [%s]\n    hs[0](%schange)\n}\n" % (
        takes, "hold" if h == "local" else "give", gives)
    return text


STOP = ("value changed while a view of it is in use", "StringBuilder changed while")


def run_cell(ironc, flags, work, item):
    key, cell = item
    name = key.replace("/", "_")
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(program(cell))
    env = dict(os.environ, IRON_OFFLINE="1")
    p = subprocess.run([ironc, "build", "--borrow-check=off", *flags, path, "-o", name + ".bin"], cwd=work, env=env,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode != 0:
        return key, "does not build:\n" + p.stdout.decode(errors="replace")
    binary = os.path.join(work, name + ".bin")
    p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", binary], cwd=work,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    os.unlink(binary)
    err, out = p.stderr.decode(errors="replace"), p.stdout.decode(errors="replace")
    if re.search(r"Invalid (read|write)|uninitialised", err):
        return key, "a memory error:\n" + err
    want, stops = cell[3], cell[5]
    lines = out.splitlines()
    if stops:
        if not any(s in err for s in STOP):
            return key, f"did not stop (exit {p.returncode}), printed {lines}\n{err}"
        if lines != [want]:
            return key, f"printed {lines} before the stop"
    elif p.returncode != 0 or lines != [want, want]:
        return key, f"exit {p.returncode}, printed {lines}, expected {want!r} twice\n{err}"
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {"--jobs": "4", "--only": "", "--part": "0/1"}
    flags, rest, whole = [], argv[2:], False
    while rest:
        a = rest.pop(0)
        if a in opt:
            opt[a] = rest.pop(0)
        elif a == "--all":
            whole = True
        elif a == "--release":
            flags = ["--release"]
        else:
            sys.exit("unknown argument: " + a)
    if subprocess.run(["sh", "-c", "command -v valgrind"], stdout=subprocess.DEVNULL).returncode:
        print("view_value_pins SKIPPED (no valgrind)")
        return 0
    k, n = (int(x) for x in opt["--part"].split("/"))
    todo = [c for c in cells(whole) if opt["--only"] in c[0]]
    todo = todo[k::n]
    bad = []
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt["--jobs"])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, flags, work, c), todo):
            if why:
                bad.append(key)
                print(f"FAIL {key}: {why}")
    stops = sum(c[1][5] for c in todo)
    print(f"view_value_pins: {len(todo)} programs, {stops} that must stop, {len(bad)} failed")
    return 1 if bad or not todo else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
