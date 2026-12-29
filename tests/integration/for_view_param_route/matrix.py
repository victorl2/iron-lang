#!/usr/bin/env python3
"""A loop over a view parameter is held against a change the function makes
through an interface (#2726).

`func walk(v: View[T], var c: Change) { for s in v { c.go(); use(s) } }`
cannot say what `v` is a view of, and reads no body for `c.go()`. The call
`walk(xs.view(), c)` can: when some implementation of `Change.go` changes an
element of `xs`, or `xs` itself, while the variable of the loop is read
after the call in the same round, the call is E0377 (a clash of `walk`,
borrow_structural.c; which calls are followed by a read is answered by
iron_borrow_operand_round_reads_after in borrow_operands.c).

This writes one program for every combination that makes sense of

  list    a growable list, a bounded vector, an array of fixed size
  form    how the function loops over what it is given: the parameter, a
          slice of it, a `val` bound to it, a `ViewMut` parameter, a list
          in one element of it (`for s in v[0].list`), the list in each
          element (`for s in h.list` in `for h in v`), a view of that
          list (`for s in h.list.view()`); and who the function is: a
          function, one that hands the view on to it, a method, a method
          called through an interface, a lambda bound to a `val`; and a
          function that runs in its loop a function it is given beside
          the view, named or written as a lambda at the call, or given
          to the function that makes the view, which may make it of a
          list it was given (`var l`); and the same loop with no view:
          over the list by its name, over a `var` parameter, over a list
          of the receiver (an array of fixed size or a bounded vector
          has no pin either)
  route   how the change is reached: an interface value that is a `var`
          parameter, a local of the function, a global; a function that
          calls through the interface; a `drop` block that does; a
          lambda that does, given to a call in the loop or bound to a
          `val` and called there; and a function called by name, for
          comparison
  change  the elements replaced, a part of each element replaced, a list
          inside an element added to, the list added to, the list cleared;
          and the elements of another list replaced (nothing the loop
          reads)
  use     the variable read after the call, before it, before it with a
          `break` after the call, after it with a `break`, not at all,
          lent to the call, read by a lambda called after the call, read
          before the call in an inner loop, read on another path than the
          call
  element a String; an object that holds a String, an interface value, a
          list, a StringBuilder

and holds each program to this:

  - the element changed through an interface while the variable is read
    after the call, lent to it or read by a lambda called after it: E0377
    in the three modes (must_reject); with a function given beside the
    view that makes the change, whatever the use;
  - the same change with the variable read before the call only, not at
    all, or on another path, and a change of another list whatever the
    use: accepted in the three modes (must_accept): the rule waits for
    the read, and compares the list;
  - a program that `check --borrow-check=strict` accepts is accepted in
    the unchecked mode too, builds, and under valgrind makes no memory
    error: it runs to its end or is stopped by a panic;
  - but for the cells of KNOWN_GAPS, each with the open issue that holds
    it, which are accepted and read freed memory. When one of them stops
    doing so this fails: take it out of the list;
  - and for the cells of MAIN_REJECTS, which this rule accepts and another
    rule rejects (an open issue each). When one is accepted again this
    fails: take it out of the list.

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
# (or None), the statement that changes a list inside it (or None)
ELEMS = {
    "str": ("", "String", "name({i})", 'println($.upper())', None, None),
    "obj": ("object W {\n    var n: Int\n    var tag: String\n    init(i: Int) {\n        self.n = i\n        self.tag = name(i)\n    }\n}\n",
            "W", "W({i})", 'println($.tag.upper())', "P.tag = name(9)", None),
    "objiface": ("interface Shape {\n    readonly func label() -> String\n}\nobject Circle impl Shape {\n    val tag: String\n    readonly func label() -> String { return self.tag }\n}\n"
                 "object Holder {\n    var shape: Shape\n    var note: String\n    init(i: Int) {\n        self.shape = Circle(name(i))\n        self.note = name(i + 10)\n    }\n}\n",
                 "Holder", "Holder({i})", 'println("{$.shape.label().upper()} {$.note}")', "P.shape = Circle(name(9))", None),
    "objlist": ("object L {\n    var n: Int\n    var items: [String]\n    init(i: Int) {\n        self.n = i\n        self.items = [name(i), name(i + 1)]\n    }\n}\n",
                "L", "L({i})", 'println($.items[0].upper())', "P.items = [name(9)]",
                "for i in range(40) { P.items.push(name(i)) }"),
    "objbuilder": ("object Row {\n    var sb: StringBuilder\n    var n: Int\n    init(n: Int) {\n        self.sb = StringBuilder.with_capacity(8)\n        self.sb.push_str(\"ab\")\n        self.n = n\n    }\n}\n",
                   "Row", "Row({i})", 'val b = $.sb.bytes()\n    println("{b[0]}")', None,
                   'for i in range(400) { P.sb.push_str("more text for the builder") }'),
}
KINDS = {"growable": "[T]", "bounded": "[T; <=4]", "fixed": "[T; 2]"}
FORMS = ["param", "slice", "val", "mut", "relay", "method", "ifacewalker", "lambda",
         "under", "nested",
         "nestview", "fnparam", "fnlambda", "fnrelay", "fnloop",
         "varlist", "varloop", "selfloop"]
ROUTES = ["iface", "ifval", "ifglobal", "ifhelper", "ifdrop", "iflambda", "ifbound", "direct"]
CHANGES = ["element", "part", "inside", "push", "clear", "other"]
USES = ["after", "before", "break", "afterbreak", "none", "lent", "lambda", "inner", "cond"]
GIVEN = ["view", "val", "var", "slice", "call", "field", "self"]

# What is still accepted and reads freed memory: name pattern -> the issue.
KNOWN_GAPS = [
    # A lambda bound to a `val` that loops over its own view parameter: the
    # parameter is not placed on the argument where the lambda is run.
    (r".*_lambda_(direct|ifglobal|ifval)_(element|part)_(after|lent)_objiface", 2696),
]

# Cells the rule accepts that another rule rejects, with the open issue that
# holds them: the programs run clean. When one is accepted again this fails:
# take it out of the list.
MAIN_REJECTS = [
    (r".*_givencall_(iface|ifglobal)_(element|part)_before_objiface", 2780),
]


def indent(text, by):
    return "\n".join((by + line) if line else line for line in text.split("\n"))


def program(kind, form, route, change, use, elem, given="view"):
    edecl, T, mk, read, part, inside = ELEMS[elem]
    ty = KINDS[kind].replace("T", T)

    def m(i):
        return mk.replace("{i}", str(i))

    def changed(place):
        if change in ("element", "other"):
            return f"{place}[0] = {m(8)}\n{place}[1] = {m(9)}"
        if change == "part":
            return None if part is None else part.replace("P", place + "[0]") + "\n" + part.replace("P", place + "[1]")
        if change == "inside":
            return None if inside is None else inside.replace("P", place + "[0]") + "\n" + inside.replace("P", place + "[1]")
        if change == "push":
            return f"for i in range(40) {{ {place}.push({mk.replace('{i}', 'i')}) }}" if kind == "growable" else None
        if change == "clear":
            return None if kind == "fixed" else f"{place}.clear()"
        return None

    # where the list is, for the one who gives the view
    place = {"field": "g.xs", "self": "store.xs"}.get(given, "xs")
    other = {"field": "g.ys", "self": "store.ys"}.get(given, "ys")
    # the list is in an element of what the view is of
    inner = form in ("under", "nested", "nestview")
    given_fn = form in ("fnparam", "fnlambda", "fnrelay", "fnloop", "varlist", "varloop")
    selfloop = form == "selfloop"
    if inner:
        place, other = "xs[K].list", "ys[K].list"
    if selfloop:
        place, other = "store.xs", "store.ys"
        if route == "ifdrop":
            return None
    ch = changed(other if change == "other" else place)
    if ch is None:
        return None
    if inner:
        ch = ch.replace("[K]", "[0]") + "\n" + ch.replace("[K]", "[1]")
    if use == "lent" and route not in ("iface", "ifval", "ifglobal"):
        return None
    if form == "lambda" and route in ("iface", "ifhelper", "ifdrop"):
        return None          # a function value has no `var` parameter
    if form == "lambda" and route in ("iflambda", "ifbound"):
        return None
    if given_fn and (route not in ("ifglobal", "direct") or use == "lent"):
        return None          # the function given is the route
    if use == "lambda" and elem not in ("str", "obj"):
        return None          # a lambda does not capture the others
    if given != "view" and form != "param":
        return None
    vt = "ViewMut" if form == "mut" else "View"
    src = NAME + edecl
    if inner:
        src += (f"object In {{\n    var n: Int\n    var list: {ty}\n"
                f"    init() {{\n        self.n = 1\n        self.list = [{m(1)}, {m(2)}]\n    }}\n}}\n"
                "var xs: [In] = [In(), In()]\nvar ys: [In] = [In(), In()]\n")
    elif given in ("field", "self") or selfloop:
        src += (f"object Crate {{\n    var n: Int\n    var xs: {ty}\n    var ys: {ty}\n"
                f"    init() {{\n        self.n = 1\n        self.xs = [{m(1)}, {m(2)}]\n"
                f"        self.ys = [{m(3)}, {m(4)}]\n    }}\n"
                "GIVE}\n"
                f"var {place.split('.')[0]} = Crate()\n")
    else:
        src += f"var xs: {ty} = [{m(1)}, {m(2)}]\nvar ys: {ty} = [{m(3)}, {m(4)}]\n"
    if given == "var":
        src += f"var zs: {ty} = [{m(5)}, {m(6)}]\n"
    if given == "call":
        src += f"func same(v: View[{T}]) -> View[{T}] {{ return v }}\n"
    # the route
    if route == "direct":
        src += f"func chg() {{\n{indent(ch, '    ')}\n}}\n"
        call = "chg()"
    else:
        src += (f"interface Change {{\n    func go() -> Void\n    func take(h: {T}) -> Void\n}}\n"
                "object Doer impl Change {\n    var k: Int\n    init() { self.k = 1 }\n"
                f"    func go() -> Void {{\n{indent(ch, '        ')}\n    }}\n"
                f"    func take(h: {T}) -> Void {{\n{indent(ch, '        ')}\n{indent(read.replace('$', 'h'), '        ')}\n    }}\n}}\n"
                "object Idle impl Change {\n    var k: Int\n    init() { self.k = 1 }\n"
                "    func go() -> Void { self.k += 1 }\n"
                f"    func take(h: {T}) -> Void {{ self.k += 1 }}\n}}\n")
        if route in ("ifglobal", "ifdrop", "iflambda", "ifbound"):
            src += "var gc: Change = Doer()\n"
        if route == "ifhelper":
            src += "func relay(var c: Change) { c.go() }\n"
        if route == "iflambda":
            src += "func run(f: func() -> Void) { f() }\n"
        if route == "ifdrop":
            src += ("object Fuse {\n    var n: Int\n    init(n: Int) { self.n = n }\n"
                    "    drop { gc.go() }\n}\n")
        call = {"iface": "c.go()", "ifval": "c.go()", "ifglobal": "gc.go()",
                "ifhelper": "relay(c)", "iflambda": "run(func() { gc.go() })", "ifbound": "q()",
                "ifdrop": 'if v.len() > 0 {\n    val f = Fuse(1)\n    println("{f.n}")\n}'}[route]
        if use == "lent":
            call = {"iface": "c.take(s)", "ifval": "c.take(s)", "ifglobal": "gc.take(s)"}[route]
    if given_fn:
        if route != "direct":
            src += "func via() { gc.go() }\n"
        call = "f()"
    rd = read.replace("$", "s")
    body = {
        "after": f"{call}\n{rd}",
        "before": f"{rd}\n{call}",
        "break": f"{rd}\n{call}\nbreak",
        "afterbreak": f"{call}\n{rd}\nbreak",
        "none": call,
        "lent": call,
        "lambda": f"val k = func() {{\n{indent(rd, '    ')}\n}}\n{call}\nk()",
        "inner": f"for j in range(2) {{\n{indent(rd, '    ')}\n{indent(call, '    ')}\n}}",
        "cond": f"if v.len() > 5 {{\n{indent(call, '    ')}\n}} else {{\n{indent(rd, '    ')}\n}}",
    }[use]
    extra_param = ", var c: Change" if route in ("iface", "ifhelper") else ""
    extra_arg = ", c" if route in ("iface", "ifhelper") else ""
    if given_fn:
        extra_param = ", f: func() -> Void"
        named = "chg" if route == "direct" else "via"
        extra_arg = ", " + (f"func() {{ {named}() }}" if form == "fnlambda" else named)
    local = "    var c: Change = Doer()\n" if route == "ifval" else ""
    if route == "ifbound":
        local = "    val q = func() { gc.go() }\n"
    it = {"slice": "v.slice(0, 2)", "val": "w"}.get(form, "v")
    bound = "    val w = v\n" if form == "val" else ""
    loop = f"{local}{bound}    for s in {it} {{\n{indent(body, '        ')}\n    }}\n"
    if form == "under":
        loop = f"{local}    for s in v[0].list {{\n{indent(body, '        ')}\n    }}\n"
    elif form in ("nested", "nestview"):
        part_of = "h.list.view()" if form == "nestview" else "h.list"
        loop = (f"{local}    for h in v {{\n        for s in {part_of} {{\n{indent(body, '            ')}\n"
                "        }\n    }\n")
    params = f"v: {vt}[{'In' if inner else T}]{extra_param}"
    view = "xs.view_mut()" if form == "mut" else "xs.view()"
    pre = ""
    if given == "val":
        pre, view = "    val w = xs.view()\n", "w"
    elif given == "var":
        pre = "    var w = zs.view()\n    if xs.len() > 1 { w = xs.view() }\n"
        view = "w"
    elif given == "slice":
        view = "xs.view().slice(0, 2)"
    elif given == "call":
        view = "same(xs.view())"
    elif given == "field":
        view = "g.xs.view()"
    elif given == "self":
        view = "self.xs.view()"
    main = ""
    if route in ("iface", "ifhelper"):
        main += "    var c: Change = Doer()\n"
    if route != "direct":
        main += "    var idle: Change = Idle()\n    idle.go()\n"
    if form == "method":
        src += ("object Walker {\n    var n: Int\n    init() { self.n = 0 }\n"
                f"    func walk({params}) -> Void {{\n{indent(loop, '    ')}    }}\n}}\n")
        main += f"    var w = Walker()\n    w.walk({view}{extra_arg})\n"
    elif form == "ifacewalker":
        src += (f"interface Runner {{\n    func over({params}) -> Void\n}}\n"
                "object X impl Runner {\n    var n: Int\n    init() { self.n = 0 }\n"
                f"    func over({params}) -> Void {{\n{indent(loop, '    ')}    }}\n}}\n")
        main += f"    var r: Runner = X()\n    r.over({view}{extra_arg})\n"
    elif form == "lambda":
        main += (f"    val walk = func({params}) {{\n{indent(loop, '    ')}    }}\n"
                 f"    walk({view}{extra_arg})\n")
    elif form == "fnrelay":
        # the view is made by a function that hands on the function it is given
        src += (f"func walk({params}) {{\n{loop}}}\n"
                f"func outer(f: func() -> Void) {{\n    walk({view}, f)\n}}\n")
        main += f"    outer({extra_arg[2:]})\n"
    elif form == "varlist":
        # the view is of a list the function that makes it was given
        src += (f"func walk({params}) {{\n{loop}}}\n"
                f"func outer(var l: {ty}, f: func() -> Void) {{\n    walk(l.view(), f)\n}}\n")
        main += f"    outer(xs{extra_arg})\n"
    elif form == "varloop":
        # no view: the loop is over a `var` parameter
        src += f"func walk(var l: {ty}, f: func() -> Void) {{\n{loop.replace(' in v ', ' in l ')}}}\n"
        main += f"    walk(xs{extra_arg})\n"
    elif selfloop:
        # no view: the loop is over a list of the receiver
        give = (f"    func each({extra_param[2:]}) -> Void {{\n"
                f"{indent(loop.replace(' in v ', ' in self.xs '), '    ')}    }}\n")
        src = src.replace("GIVE}", give + "}")
        main += f"    store.each({extra_arg[2:]})\n"
    elif form == "fnloop":
        # no view: the loop is over the list by its name
        src += f"func walk(f: func() -> Void) {{\n{loop.replace(' in v ', ' in xs ')}}}\n"
        main += f"    walk({extra_arg[2:]})\n"
    else:
        src += f"func walk({params}) {{\n{loop}}}\n"
        if form == "relay":
            src += f"func outer({params}) {{\n    walk(v{extra_arg})\n}}\n"
            main += f"    outer({view}{extra_arg})\n"
        elif given == "self":
            give = (f"    func run({extra_param[2:]}) -> Void {{\n        walk({view}{extra_arg})\n    }}\n")
            src = src.replace("GIVE}", give + "}")
            main += f"    store.run({extra_arg[2:]})\n"
        else:
            main += f"{pre}    walk({view}{extra_arg})\n"
    src = src.replace("GIVE}", "}")
    src += f"func main() {{\n{main}    println(\"done\")\n}}\n"
    return src


def cells():
    out = []
    for kind in KINDS:
        for form in FORMS:
            for route in ROUTES:
                for change in CHANGES:
                    for use in USES:
                        for elem in ELEMS:
                            # every use and element for the function itself;
                            # the other forms with two elements and the uses
                            # that tell the rule apart
                            if form != "param" and (elem not in ("str", "objiface") or
                                                    use not in ("after", "before", "lent")):
                                continue
                            src = program(kind, form, route, change, use, elem)
                            if src is None:
                                continue
                            name = f"{kind}_{form}_{route}_{change}_{use}_{elem}"
                            out.append((name, src, kind, form, route, change, use, elem))
    # how the caller names the view it gives
    for kind in KINDS:
        for given in GIVEN[1:]:
            for route in ("iface", "ifglobal", "direct"):
                for change in CHANGES:
                    for use in ("after", "before", "lent"):
                        for elem in ("str", "objiface"):
                            src = program(kind, "param", route, change, use, elem, given)
                            if src is None:
                                continue
                            name = f"{kind}_given{given}_{route}_{change}_{use}_{elem}"
                            out.append((name, src, kind, "param", route, change, use, elem))
    return out


def reaches_element(change):
    return change in ("element", "part", "inside")


def copied(kind, form):
    # A loop over an array of fixed size or a bounded vector that is not a
    # view walks the elements as they were when it started (#2288): a
    # round after the call reads them, whatever this round read.
    # A loop over a view of such an array in the variable of the loop
    # around reads that variable on every round.
    return form in ("under", "nested", "nestview", "selfloop") and kind != "growable"


def must_reject(kind, form, route, change, use):
    # (A lambda that loops over its own view parameter is #2696.)
    if route == "direct" or form == "lambda" or not reaches_element(change):
        return False
    # A function given beside the view: what the loop reads after it ran
    # is not asked, as for a change it makes by name.
    if form in ("fnparam", "fnlambda", "fnrelay", "varlist"):
        return True
    # (The same loop over the list by its name, over a `var` parameter or
    # over a list of the receiver: a growable list is pinned, and its
    # round keeps the element.)
    if form in ("fnloop", "varloop", "selfloop"):
        return kind != "growable"
    return (use in ("after", "afterbreak", "lent", "lambda", "inner") or
            (copied(kind, form) and use == "before"))


def must_accept(kind, form, route, change, use):
    if route == "direct":
        return False
    if change == "other":
        # (Under the receiver the rule of the loop variable takes a change
        # of another list of the same object for a change of the element:
        # so it does on main.)
        return form != "selfloop"
    if copied(kind, form) or form in ("fnparam", "fnlambda", "fnrelay", "fnloop", "varlist", "varloop"):
        return False
    # (A `drop` block is placed by the type of what is read, not by the
    # flow: the read of an element that holds an interface value may run
    # any block.)
    return route != "ifdrop" and reaches_element(change) and use in ("before", "break", "none", "cond")


def known_gap(name, listed=None):
    for pat, issue in (KNOWN_GAPS if listed is None else listed):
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
    name, src, kind, form, route, change, use, elem = cell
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
    other = known_gap(name, MAIN_REJECTS)
    if other and strict:
        return name, "BAD", f"listed as rejected by another rule (#{other}) and accepted: take it out of MAIN_REJECTS"
    if not strict:
        if other:
            return name, "reject", f"#{other}"
        if must_accept(kind, form, route, change, use):
            return name, "BAD", "rejected, and the rule accepts this"
        if gap:
            return name, "BAD", f"listed as a gap of #{gap} and rejected: take it out of KNOWN_GAPS"
        return name, "reject", ""
    if must_reject(kind, form, route, change, use) and not gap:
        return name, "BAD", "accepted, and the rule rejects this"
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
        print("for_view_param_route_matrix SKIPPED: no valgrind")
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
    print("for_view_param_route_matrix OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
