#!/usr/bin/env python3
"""A function that loops under an element of a view parameter while it runs
a function it is given holds that place for its caller (#2607).

`func walk(v: View[Big], f: func() -> Void) { for s in v[0].parts { f(); use(s) } }`
cannot say what `v` is a view of. The call `walk(xs.view(), chg)` can: the
loop is over `xs[..].parts`, and when `chg` changes that, an element of
`xs` or `xs` itself the call is E0377 (loops_during and callee_loop_holds
in borrow_structural.c; a view parameter roots the path of a loop as the
receiver and a `var` parameter do).

This writes one program for every combination that makes sense of

  part    what the loop is over: an array of fixed size, a bounded vector,
          a growable list
  elem    its elements: an object that holds a String, a String, an object
          that holds an interface value
  form    how the function loops: over the part of one element, over a
          view of it, through a slice of the parameter, a `ViewMut`
          parameter, a `val` bound to the parameter, the part of the
          variable of a loop over the parameter, a view of that, a view
          of the part handed on to a function that loops over it, a part
          of an object stored in the element
  who     the function; one that hands the view and the function on to
          it; a method; a method called through an interface; the
          function given written as a lambda at the call, or bound to a
          `val`; a function that makes the view and is given the function;
          a method that gives a view of a list of its receiver; a function
          that makes the view of a list it is given for a `var` parameter
  given   the view is of a growable list, of an array of fixed size
  change  what the function given does: an element of the part replaced, a
          part of such an element replaced, the part replaced, the element
          of the view replaced, the list the view is of added to, the part
          added to; an element of another list replaced, nothing
  route   the change is made by the function given, or by a method it
          calls through an interface

and holds each program to this:

  - a change of what the loop reads: E0377 in the three modes; but where
    the part is a growable list, whose loop pins its buffer and whose
    round keeps the element, the list the view is of may grow and an
    element may be replaced through an interface, as under a `var`
    parameter: what is accepted there runs clean;
  - a change of another list, and no change: accepted in the three modes;
  - a program that is accepted builds, and under valgrind makes no memory
    error;
  - but for the cells of KNOWN_GAPS, each with the open issue that holds
    it, which are accepted and read freed memory. When one of them stops
    doing so this fails: take it out of the list.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--report FILE]

--stride N takes every Nth program. --report writes one line per program:
its name, the verdict and what the run did.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

# element kinds: declarations, type, constructor, the statement that reads
# the variable `$`, the statement that changes a part of the element at P
ELEMS = {
    "obj": ("object P {\n    var n: Int\n    var tag: String\n    init(i: Int) {\n        self.n = i\n        self.tag = name(i)\n    }\n}\n",
            "P", "P({i})", "println($.tag.upper())", "P.tag = name(9)"),
    "str": ("", "String", "name({i})", "println($.upper())", None),
    "iface": ("interface Shape {\n    readonly func label() -> String\n}\nobject Circle impl Shape {\n    val tag: String\n    readonly func label() -> String { return self.tag }\n}\n"
              "object P {\n    var shape: Shape\n    var note: String\n    init(i: Int) {\n        self.shape = Circle(name(i))\n        self.note = name(i + 10)\n    }\n}\n",
              "P", "P({i})", 'println("{$.shape.label().upper()} {$.note}")', "P.shape = Circle(name(9))"),
}
PARTS = {"fixed": "[T; 2]", "bounded": "[T; <=4]", "growable": "[T]"}
FORMS = ["under", "underview", "slice", "mut", "val", "nested", "nestview", "handon", "deep"]
WHO = ["func", "relay", "method", "iface", "lambda", "bound", "maker", "selfview", "varparam"]
GIVEN = ["list", "array"]
CHANGES = ["elem", "part", "whole", "outer", "push", "inpush", "other", "none"]
ROUTES = ["direct", "iface"]

# What is still accepted and reads freed memory: name pattern -> the issue.
KNOWN_GAPS = [
]


def indent(text, by):
    return "\n".join((by + line) if line else line for line in text.split("\n"))


def program(part, elem, form, who, given, change, route):
    edecl, T, mk, read, part_change = ELEMS[elem]
    pty = PARTS[part].replace("T", T)

    def m(i):
        return mk.replace("{i}", str(i))

    if given == "array" and who in ("selfview", "varparam"):
        return None
    if given == "array" and change == "push":
        return None
    lst = "store.xs" if who == "selfview" else "xs"
    oth = "store.ys" if who == "selfview" else "ys"
    sub = ".mid.parts" if form == "deep" else ".parts"

    def changed(base):
        out = []
        for k in (0, 1):
            pl = f"{base}[{k}]{sub}"
            if change in ("elem", "other"):
                out.append(f"{pl}[0] = {m(8)}\n{pl}[1] = {m(9)}")
            elif change == "part":
                if part_change is None:
                    return None
                out.append(part_change.replace("P", pl + "[0]") + "\n" + part_change.replace("P", pl + "[1]"))
            elif change == "whole":
                out.append(f"{pl} = [{m(8)}, {m(9)}]")
            elif change == "outer":
                out.append(f"{base}[{k}] = Big()")
            elif change == "inpush":
                if part != "growable":
                    return None
                out.append(f"for i in range(40) {{ {pl}.push({mk.replace('{i}', 'i')}) }}")
        if change == "push":
            return f"for i in range(40) {{ {base}.push(Big()) }}"
        if change == "none":
            return 'println("idle")'
        return "\n".join(out)

    ch = changed(oth if change == "other" else lst)
    if ch is None:
        return None
    src = NAME + edecl
    if form == "deep":
        src += (f"object Mid {{\n    var n: Int\n    var parts: {pty}\n"
                f"    init() {{\n        self.n = 1\n        self.parts = [{m(1)}, {m(2)}]\n    }}\n}}\n"
                "object Big {\n    var n: Int\n    var mid: Mid\n"
                "    init() {\n        self.n = 1\n        self.mid = Mid()\n    }\n}\n")
    else:
        src += (f"object Big {{\n    var n: Int\n    var parts: {pty}\n"
                f"    init() {{\n        self.n = 1\n        self.parts = [{m(1)}, {m(2)}]\n    }}\n}}\n")
    lty = "[Big]" if given == "list" else "[Big; 2]"
    vt = "ViewMut" if form == "mut" else "View"
    mk_view = "view_mut" if form == "mut" else "view"
    fty = "func() -> Void"
    rd = read.replace("$", "s")
    body = f"f()\n{rd}"
    if form in ("under", "mut", "deep"):
        loop = f"for s in v[0]{sub} {{\n{indent(body, '    ')}\n}}\n"
    elif form == "underview":
        loop = f"for s in v[0].parts.view() {{\n{indent(body, '    ')}\n}}\n"
    elif form == "slice":
        loop = f"for s in v.slice(0, 1)[0].parts {{\n{indent(body, '    ')}\n}}\n"
    elif form == "val":
        loop = f"val w = v\nfor s in w[0].parts {{\n{indent(body, '    ')}\n}}\n"
    elif form in ("nested", "nestview"):
        over = "h.parts.view()" if form == "nestview" else "h.parts"
        loop = f"for h in v {{\n    for s in {over} {{\n{indent(body, '        ')}\n    }}\n}}\n"
    else:
        loop = "inner(v[0].parts.view(), f)\n"
        src_inner = f"func inner(p: View[{T}], f: {fty}) {{\n    for s in p {{\n{indent(body, '        ')}\n    }}\n}}\n"
    params = f"v: {vt}[Big], f: {fty}"
    walk = f"func walk({params}) {{\n{indent(loop, '    ')}}}\n"
    store = ""
    if who == "selfview":
        store = ("object Store {\n    var n: Int\n    var xs: [Big]\n    var ys: [Big]\n"
                 "    init() {\n        self.n = 1\n        self.xs = [Big(), Big()]\n        self.ys = [Big(), Big()]\n    }\n"
                 f"    func run(f: {fty}) -> Void {{\n        walk(self.xs.{mk_view}(), f)\n    }}\n}}\n")
        globals_ = "var store = Store()\n"
    else:
        globals_ = f"var xs: {lty} = [Big(), Big()]\nvar ys: {lty} = [Big(), Big()]\n"
    # the function given
    if route == "iface":
        fn = ("interface Change {\n    func go() -> Void\n}\n"
              "object Doer impl Change {\n    var k: Int\n    init() { self.k = 1 }\n"
              f"    func go() -> Void {{\n{indent(ch, '        ')}\n    }}\n}}\n"
              "object Idle impl Change {\n    var k: Int\n    init() { self.k = 1 }\n"
              "    func go() -> Void { self.k += 1 }\n}\n"
              "var gc: Change = Doer()\nvar idle: Change = Idle()\n"
              "func chg() {\n    idle.go()\n    gc.go()\n}\n")
    else:
        fn = f"func chg() {{\n{indent(ch, '    ')}\n}}\n"
    # declarations in an order that needs no forward use of a type
    if who == "selfview":
        # (the method of the store calls walk, declared after it)
        src += globals_.replace("var store = Store()\n", "")
        if form == "handon":
            src += src_inner
        src += walk + store + "var store = Store()\n" + fn
    else:
        src += globals_ + fn
        if form == "handon":
            src += src_inner
        if who in ("method",):
            src += ("object Walker {\n    var n: Int\n    init() { self.n = 0 }\n"
                    f"    func walk({params}) -> Void {{\n{indent(loop, '        ')}    }}\n}}\n")
        elif who == "iface":
            src += (f"interface Runner {{\n    func over({params}) -> Void\n}}\n"
                    "object X impl Runner {\n    var n: Int\n    init() { self.n = 0 }\n"
                    f"    func over({params}) -> Void {{\n{indent(loop, '        ')}    }}\n}}\n")
        else:
            src += walk
    view = f"xs.{mk_view}()"
    main = ""
    if who in ("func",):
        main = f"    walk({view}, chg)\n"
    elif who == "relay":
        src += f"func outer({params}) {{\n    walk(v, f)\n}}\n"
        main = f"    outer({view}, chg)\n"
    elif who == "method":
        main = f"    var w = Walker()\n    w.walk({view}, chg)\n"
    elif who == "iface":
        main = f"    var r: Runner = X()\n    r.over({view}, chg)\n"
    elif who == "lambda":
        main = f"    walk({view}, func() {{ chg() }})\n"
    elif who == "bound":
        main = f"    val k = func() {{ chg() }}\n    walk({view}, k)\n"
    elif who == "maker":
        src += f"func outer(f: {fty}) {{\n    walk({view}, f)\n}}\n"
        main = "    outer(chg)\n"
    elif who == "selfview":
        main = "    store.run(chg)\n"
    elif who == "varparam":
        src += f"func outer(var l: [Big], f: {fty}) {{\n    walk(l.{mk_view}(), f)\n}}\n"
        main = "    outer(xs, chg)\n"
    src += f"func main() {{\n{main}    println(\"done\")\n}}\n"
    return src


def cells():
    out = []
    seen = set()

    def add(part, elem, form, who, given, change, route):
        name = f"{part}_{elem}_{form}_{who}_{given}_{change}_{route}"
        if name in seen:
            return
        src = program(part, elem, form, who, given, change, route)
        if src is None:
            return
        seen.add(name)
        out.append((name, src, part, form, change, route))

    # every form by everyone and every change, for an array of objects
    for form in FORMS:
        for who in WHO:
            for change in CHANGES:
                add("fixed", "obj", form, who, "list", change, "direct")
    # every kind of part and of element, both kinds of source and both
    # routes: by form for the function, by who for the plain loop
    for part in PARTS:
        for elem in ELEMS:
            for given in GIVEN:
                for change in CHANGES:
                    for route in ROUTES:
                        for form in FORMS:
                            add(part, elem, form, "func", given, change, route)
                        for who in WHO:
                            add(part, elem, "under", who, given, change, route)
    return out


def must_reject(part, form, change, route):
    if change in ("other", "none"):
        return False
    if part == "growable":
        # A loop over a growable list pins its buffer and its round keeps
        # the element, wherever the list lies, as the same loop does under
        # a `var` parameter, under the receiver and in the function that
        # owns the list. So the list the view is of may grow, unless a
        # loop over the view itself is running ...
        if change == "push" and form not in ("nested", "nestview"):
            return False
        # ... and an element replaced through an interface is the round's
        # to keep, unless the loop is over a view of the part, which has
        # no pin.
        if route == "iface" and change in ("elem", "part") and form not in ("underview", "nestview", "handon"):
            return False
    return True


def known_gap(name):
    for pat, issue in KNOWN_GAPS:
        if re.fullmatch(pat, name):
            return issue
    return None


def run(cmd, timeout):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return -1, "timeout"


def one(ironc, work, cell):
    name, src, part, form, change, route = cell
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(src)
    verdicts = []
    for mode in ("strict", "on", None):
        cmd = [ironc, "check", "--borrow-check=off"] + ([f"--borrow-check={mode}"] if mode else []) + [path]
        rc, out = run(cmd, 300)
        codes = sorted(set(re.findall(r"error\[(E\d+)\]", out)))
        if rc != 0 and codes != ["E0377"]:
            return name, "BAD", f"check {mode}: rc={rc} {codes or out[-300:]}"
        verdicts.append(rc == 0)
    # the unchecked mode checks the functions marked for it only: none here
    strict, on, default = verdicts
    if strict != on:
        return name, "BAD", f"strict and on differ: {strict} {on}"
    gap = known_gap(name)
    if not strict:
        if change in ("other", "none"):
            return name, "BAD", "rejected, and the rule accepts this"
        if gap:
            return name, "BAD", f"listed as a gap of #{gap} and rejected: take it out of KNOWN_GAPS"
        return name, "reject", ""
    wrong = must_reject(part, form, change, route) and not gap
    if not default:
        return name, "BAD", "accepted with the checker and rejected without"
    exe = os.path.join(work, name + ".bin")
    rc, out = run([ironc, "build", "--borrow-check=off", path, "-o", exe], 600)
    if rc != 0:
        return name, "BAD", f"build: {out[-300:]}"
    rc, out = run(["valgrind", "-q", "--error-exitcode=99", exe], 600)
    try:
        os.remove(exe)
    except OSError:
        pass
    bad = len(re.findall(r"Invalid (read|write|free)|uninitialised", out))
    if wrong:
        return name, "BAD", f"accepted, and the rule rejects this (the run: {bad} memory errors, rc={rc})"
    if gap:
        if not bad:
            return name, "BAD", f"listed as a gap of #{gap} and runs clean: take it out of KNOWN_GAPS"
        return name, "gap", f"#{gap}"
    if bad or rc == 99 or rc == -1:
        return name, "BAD", f"accepted and the run makes {bad} memory errors (rc={rc})"
    return name, "accept", "clean" if rc == 0 else f"stopped rc={rc}"


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, report, listing = 4, 1, None, None, False
    i = 2
    while i < len(args):
        if args[i] == "-j":
            jobs = int(args[i + 1]); i += 2
        elif args[i] == "--stride":
            stride = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        elif args[i] == "--report":
            report = args[i + 1]; i += 2
        elif args[i] == "--list":
            listing = True; i += 1
        else:
            print(f"unknown argument {args[i]}")
            return 2
    todo = cells()
    if only:
        todo = [c for c in todo if only in c[0]]
    todo = todo[::stride]
    if listing:
        for c in todo:
            print(c[0])
        print(f"{len(todo)} programs")
        return 0
    if subprocess.run(["sh", "-c", "command -v valgrind"], capture_output=True).returncode != 0:
        print("for_view_element_route_matrix SKIPPED: no valgrind")
        return 0
    os.makedirs(work, exist_ok=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: one(ironc, work, c), todo))
    counts = {}
    for name, verdict, note in results:
        counts[verdict] = counts.get(verdict, 0) + 1
        if verdict == "BAD":
            print(f"FAIL {name}: {note}")
    if report:
        with open(report, "w") as f:
            for name, verdict, note in results:
                f.write(f"{name} {verdict} {note}\n")
    print(f"{len(results)} programs: " + ", ".join(f"{k} {v}" for k, v in sorted(counts.items())))
    if counts.get("BAD"):
        return 1
    print("for_view_element_route_matrix OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
