#!/usr/bin/env python3
"""A `for` loop over a view is held as the loop over what it is a view of,
whoever makes the change (#2414).

The variable of `for s in xs.view()` is the element where `xs` has it, as
the variable of `for s in xs` is. The rule for that variable (note_loop in
borrow_operands.c, #2135, #2288) names a view by its source, as the
structural rule does (view_origin, #2204), so a change that a method called
through an interface or a function value read out of storage makes is held
against the loop over a view as against the loop over the list.

This writes one program for every combination that makes sense of

  list    a growable list, a bounded vector, an array of fixed size
  place   a global, a field of a global object, a field of an element of a
          global list, a field of `self`
  form    how the loop names the view: `xs.view()` in the header, a `val`
          or a `var` bound before the loop, a slice, the result of a
          function that hands its view on, `xs.view_mut().as_view()`; and
          `plain`, the loop over the list itself, for comparison
  route   a method called through an interface, a function value read out
          of a field, a function called by name
  change  clear, pop, the list assigned, its elements replaced, a part of
          each element replaced, the object around the list replaced,
          forty pushes, forty pushes to the list on the way
  when    before the round reads its variable, or after
  element a String; an object that holds a String, a list, an interface
          value, a StringBuilder, an enum with a String, an array of
          Strings, a `nocopy` object with a `drop` block, another object;
          an enum whose payload has a `drop` block; an interface value;
          an object that holds one whose implementor is kept in a cell,
          owns a list, is optional or is matched by type; an enum with a
          list payload, alone or in an object (#2759)

and holds each program to this:

  - a loop over a view whose element is changed before the round reads
    the variable, through an interface, or through a function value when
    the list is not behind `self`, is E0377 in the three modes
    (must_reject);
  - a program that `check --borrow-check=strict` accepts is accepted in
    the unchecked mode too, builds, and under valgrind makes no memory
    error: it runs to its end or is stopped by a panic;
  - an accepted program that adds to a builder of the element before the
    round reads its variable is stopped by the pin of the builder's
    buffer, with its own panic (builder_stops, #2539);
  - but for the cells of known_gap, each with the open issue that holds
    it, which are accepted and read freed memory. When one of them stops
    doing so this fails: take it out. There is none at present.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--with-plain] [--report FILE] [--default-build] [--elems A,B]

--default-build (#2759) writes each program without `//iron:borrow`, so
that nothing is checked, for the cells whose change leaves the view a view
of its elements (the elements, a part of each, the array or the object
around it replaced where it lies: view_stays). A build without the checker of each may
make no memory error: it runs to its end or is stopped by a panic (the
cells of builder_stops by that of the builder). The cells of default_gap,
each with the open issue that holds it, may; there is none. --elems
keeps the programs of those kinds of element.

--stride N takes every Nth program. The plain loops are written for
reference and are not run unless --with-plain is given (for_round and
for_array hold them). --report writes one line per program: its name, the
verdict and what the run did.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

# element kinds: declarations, type, constructor, statements that read `s`,
# statement that changes a part of the element at place P (or None)
ELEMS = {
    "str": ("", "String", "name({i})", 'println(s.upper())', None),
    "obj": ("object W {\n    var n: Int\n    var tag: String\n    init(i: Int) {\n        self.n = i\n        self.tag = name(i)\n    }\n}\n",
            "W", "W({i})", 'println(s.tag.upper())', "P.tag = name(9)"),
    "objlist": ("object L {\n    var n: Int\n    var items: [String]\n    init(i: Int) {\n        self.n = i\n        self.items = [name(i), name(i + 1)]\n    }\n}\n",
                "L", "L({i})", 'println(s.items[0].upper())', "P.items = [name(9)]"),
    "objgrow": ("object L {\n    var n: Int\n    var items: [String]\n    init(i: Int) {\n        self.n = i\n        self.items = [name(i), name(i + 1)]\n    }\n}\n",
                "L", "L({i})", 'println(s.items[0].upper())', "for i in range(40) { P.items.push(name(i)) }"),
    "objiface": ("interface Shape {\n    readonly func label() -> String\n}\nobject Circle impl Shape {\n    val tag: String\n    readonly func label() -> String { return self.tag }\n}\n"
                 "object Holder {\n    var shape: Shape\n    var note: String\n    init(i: Int) {\n        self.shape = Circle(name(i))\n        self.note = name(i + 10)\n    }\n}\n",
                 "Holder", "Holder({i})", 'println("{s.shape.label().upper()} {s.note}")', "P.shape = Circle(name(9))"),
    "objbuilder": ("object Row {\n    var sb: StringBuilder\n    var n: Int\n    init(n: Int) {\n        self.sb = StringBuilder.with_capacity(8)\n        self.sb.push_str(\"ab\")\n        self.n = n\n    }\n}\n",
                   "Row", "Row({i})", 'val b = s.sb.bytes()\n        println("{b[0]}")',
                   'for i in range(400) { P.sb.push_str("more text for the builder") }'),
    "enum": ("object Pin {\n    var label: String\n    init(i: Int) { self.label = name(i) }\n    drop { println(\"drop pin\") }\n}\nenum Item { Empty, One(Pin) }\n",
             "Item", "Item.One(Pin({i}))",
             'match s {\n            Item.One(p) -> println(p.label.upper())\n            Item.Empty -> println("empty")\n        }', None),
    "objenum": ("enum Tag { Bare, Named(String) }\nobject E {\n    var n: Int\n    var tag: Tag\n    init(i: Int) {\n        self.n = i\n        self.tag = Tag.Named(name(i))\n    }\n}\n",
                "E", "E({i})", 'match s.tag {\n            Tag.Named(t) -> println(t.upper())\n            Tag.Bare -> println("bare")\n        }', "P.tag = Tag.Named(name(9))"),
    "objfixed": ("object F {\n    var n: Int\n    var ys: [String; 2]\n    init(i: Int) {\n        self.n = i\n        self.ys = [name(i), name(i + 1)]\n    }\n}\n",
                 "F", "F({i})", 'println(s.ys[0].upper())', "P.ys[0] = name(9)"),
    "objnocopy": ("nocopy object Res {\n    var label: String\n    init(i: Int) { self.label = name(i) }\n    drop { println(\"drop res\") }\n}\nobject N {\n    var n: Int\n    var r: Res\n    init(i: Int) {\n        self.n = i\n        self.r = Res(i)\n    }\n}\n",
                  "N", "N({i})", 'println(s.r.label.upper())', "P.r = Res(9)"),
    "objobj": ("object W {\n    var n: Int\n    var tag: String\n    init(i: Int) {\n        self.n = i\n        self.tag = name(i)\n    }\n}\nobject O {\n    var n: Int\n    var w: W\n    init(i: Int) {\n        self.n = i\n        self.w = W(i)\n    }\n}\n",
               "O", "O({i})", 'println(s.w.tag.upper())', "P.w = W(9)"),
}
# The kinds of #2759, after the others so that every program drawn before
# they were added is still the one it was: an element that is an interface
# value, or holds one whose implementor is kept in a cell, owns a list or
# is optional, and an enum with a list payload, alone or in an object.
SHAPES = ("interface Shape {\n    readonly func label() -> String\n}\n"
          "object Circle impl Shape {\n    val tag: String\n    readonly func label() -> String { return self.tag }\n}\n"
          "object Poly impl Shape {\n    val tag: String\n    val marks: [Int]\n"
          "    readonly func label() -> String { return \"{self.tag} {self.marks.sum()}\" }\n}\n"
          "object Wide impl Shape {\n    val tag: String\n    val a: Int\n    val b: Int\n    val c: Int\n    val d: Int\n"
          "    val e: Int\n    val f: Int\n    val g: Int\n    val h: Int\n    val i: Int\n    val j: Int\n    val k: Int\n    val l: Int\n"
          "    readonly func label() -> String { return \"{self.tag} {self.a + self.l}\" }\n}\n"
          "func wide(i: Int) -> Shape { return Wide(name(i), i, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, i) }\n"
          "func poly(i: Int) -> Shape { return Poly(name(i), [i, i + 1, i + 2]) }\n")
BAG = "enum Bag {\n    Items([Int]),\n    Named(String),\n    None\n}\n"
ELEMS.update({
    "iface": (SHAPES, "Shape", "poly({i})", 'println(s.label().upper())', None),
    "objwide": (SHAPES + "object HW {\n    var shape: Shape\n    var note: String\n    init(i: Int) {\n        self.shape = wide(i)\n        self.note = name(i + 10)\n    }\n}\n",
                "HW", "HW({i})", 'println("{s.shape.label().upper()} {s.note}")', "P.shape = wide(9)"),
    "objpoly": (SHAPES + "object HP {\n    var shape: Shape\n    var n: Int\n    init(i: Int) {\n        self.shape = poly(i)\n        self.n = i\n    }\n}\n",
                "HP", "HP({i})", 'println("{s.shape.label().upper()} {s.n}")', "P.shape = Circle(name(9))"),
    "objopt": (SHAPES + "func olabel(s: Shape?) -> String {\n    if s != null { return s.label() }\n    return \"none\"\n}\n"
               "object HO {\n    var shape: Shape?\n    var n: Int\n    init(i: Int) {\n        self.shape = wide(i)\n        self.n = i\n    }\n}\n",
               "HO", "HO({i})", 'println("{olabel(s.shape).upper()} {s.n}")', "P.shape = null"),
    "objarm": (SHAPES + "object HA {\n    var shape: Shape\n    var n: Int\n    init(i: Int) {\n        self.shape = poly(i)\n        self.n = i\n    }\n}\n",
               "HA", "HA({i})",
               'match s.shape {\n            Poly(sp) -> println("poly {sp.tag} {sp.marks.sum()}")\n            Circle(sc) -> println("circle {sc.tag}")\n            Wide(sw) -> println("wide {sw.tag} {sw.l}")\n        }',
               "P.shape = wide(9)"),
    "enumlist": (BAG, "Bag", "Bag.Items([{i}, {i} + 1])",
                 'match s {\n            Bag.Items(bv) -> println("items {bv.sum()}")\n            Bag.Named(bn) -> println(bn.upper())\n            Bag.None -> println("none")\n        }', None),
    "objbag": (BAG + "object HB {\n    var bag: Bag\n    var names: [String]\n    init(i: Int) {\n        self.bag = Bag.Items([i, i + 1])\n        self.names = [name(i)]\n    }\n}\n",
               "HB", "HB({i})",
               'match s.bag {\n            Bag.Items(bv) -> println("items {bv.sum()} {s.names[0]}")\n            Bag.Named(bn) -> println(bn.upper())\n            Bag.None -> println("none")\n        }',
               "P.bag = Bag.Named(name(9))"),
})
KINDS = {"bounded": "[T; <=4]", "fixed": "[T; 2]", "growable": "[T]"}
CHANGES = ["clear", "pop", "assign", "element", "part", "around", "push", "push_way"]
WHERES = ["global", "field", "element", "self"]
FORMS = ["header", "val", "var", "slice", "call", "mut", "plain"]
ROUTES = ["iface", "fnfield", "direct"]
TIMES = ["before", "after"]

def program(kind, where, form, route, change, time, elem, marker=True):
    edecl, T, mk, read, part = ELEMS[elem]
    # A list of interface values has no view (E0220).
    if elem == "iface" and kind == "growable":
        return None
    ty = KINDS[kind].replace("T", T)
    def m(i): return mk.replace("{i}", str(i))
    init = f"[{m(1)}, {m(2)}]"
    crate = (f"object Crate {{\n    var n: Int\n    var xs: {ty}\n"
             f"    init() {{\n        self.n = 1\n        self.xs = {init}\n    }}\n}}\n")
    place = {"global": "xs", "field": "g.xs", "element": "gs[0].xs", "self": "store.xs"}[where]
    # the change
    if change == "clear": ch = None if kind == "fixed" else f"{place}.clear()"
    elif change == "pop": ch = None if kind == "fixed" else f"{place}.pop()"
    elif change == "assign": ch = f"{place} = [{m(7)}, {m(8)}]"
    elif change == "element": ch = f"{place}[0] = {m(8)}\n    {place}[1] = {m(9)}"
    elif change == "part":
        ch = None if part is None else part.replace("P", place + "[0]") + "\n    " + part.replace("P", place + "[1]")
    elif change == "around":
        ch = {"field": "g = Crate()", "element": "gs[0] = Crate()"}.get(where)
    elif change == "push":
        ch = f"for i in range(40) {{ {place}.push({mk.replace('{i}', 'i')}) }}" if kind == "growable" else None
    elif change == "push_way":
        ch = "for i in range(40) { gs.push(Crate()) }" if where == "element" else None
    if ch is None: return None
    src = NAME + edecl
    if route == "iface":
        route_decl = ("interface Change {\n    func go() -> Void\n}\n"
                      "object Doer impl Change {\n    var k: Int\n    init() { self.k = 1 }\n"
                      f"    func go() -> Void {{\n    {ch}\n    }}\n}}\n")
        fty, fmk = "Change", "Doer()"
    else:
        route_decl = f"func chg() {{\n    {ch}\n}}\n"
        fty, fmk = "func() -> Void", "chg"
    body_it = {"header": "PLACE.view()", "val": "v", "plain": "PLACE", "var": "v",
               "slice": "PLACE.view().slice(0, 2)", "call": "same(PLACE.view())",
               "mut": "PLACE.view_mut().as_view()"}[form]
    if form == "call": src += f"func same(v: View[{T}]) -> View[{T}] {{ return v }}\n"
    def loop(pl, call, ind):
        s = ""
        if form == "val": s += f"{ind}val v = {pl}.view()\n"
        if form == "var": s += f"{ind}var v = {pl}.view()\n"
        s += f"{ind}for s in {body_it.replace('PLACE', pl)} {{\n"
        rd = f"{ind}    {read}\n".replace("\n        ", "\n" + ind + "    ")
        cl = f"{ind}    {call}\n"
        s += (cl + rd) if time == "before" else (rd + cl)
        return s + f"{ind}}}\n"
    if where == "self":
        # the list is a field of the object whose method loops
        fwd = "" if route == "iface" else ""
        src += ("interface Change {\n    func go() -> Void\n}\n" if route == "iface" else "")
        if route == "direct":
            call, fld, finit, late = "chg()", "", "", ""
        elif route == "iface":
            call, fld, finit, late = "self.c.go()", "    var c: Change\n", "        self.c = Idle()\n", "    store.c = Doer()\n"
            src += "object Idle impl Change {\n    var k: Int\n    init() { self.k = 0 }\n    func go() -> Void {}\n}\n"
        else:
            call, fld, finit, late = "self.f()", "    var f: func() -> Void\n", "        self.f = func() {}\n", "    store.f = chg\n"
        src += (f"object Store {{\n    var xs: {ty}\n{fld}    init() {{\n        self.xs = {init}\n{finit}    }}\n"
                + ("    //iron:borrow\n" if marker else "") + "    func run() {\n" + loop("self.xs", call, "        ") + "    }\n}\n")
        src += "var store = Store()\n"
        src += route_decl.replace("interface Change {\n    func go() -> Void\n}\n", "")
        if marker: src += "//iron:borrow\n"
        src += "func main() {\n" + late + "    store.run()\n}\n"
        return src
    if where == "global": src += f"var xs: {ty} = {init}\n"
    elif where == "field": src += crate + "var g: Crate = Crate()\n"
    else: src += crate + "var gs: [Crate] = [Crate()]\n"
    src += route_decl
    if route == "iface": mkr, call = "    var c: Change = Doer()\n", "c.go()"
    elif route == "fnfield":
        src += "object Hooks {\n    var f: func() -> Void\n    init(f: func() -> Void) { self.f = f }\n}\n"
        mkr, call = "    val h = Hooks(chg)\n", "h.f()"
    else: mkr, call = "", "chg()"
    if marker: src += "//iron:borrow\n"
    src += "func main() {\n" + mkr + loop(place, call, "    ") + "}\n"
    return src


def cases(with_plain):
    for elem in ELEMS:
        for kind in KINDS:
            for where in WHERES:
                for form in FORMS:
                    if form == "plain" and not with_plain:
                        continue
                    for route in ROUTES:
                        for change in CHANGES:
                            for time in TIMES:
                                if program(kind, where, form, route, change, time, elem) is not None:
                                    yield (kind, where, form, route, change, time, elem)


def must_reject(c):
    kind, where, form, route, change, time, elem = c
    if form == "plain" or time != "before" or change == "push_way":
        return False
    return route == "iface" or (route == "fnfield" and where != "self")


def known_gap(c):
    """The open issue that holds this cell, or None. None is open: the
    rule does not follow a function value to a list behind `self`
    (#2289), and the round keeps the variable instead (an interface value
    under a view as well, #2759; the buffer of a builder is pinned,
    #2539, see builder_stops)."""
    return None


def builder_stops(c):
    """A builder of the element that is added to under the round that
    reads it: the round has pinned its buffer, and a program the checker
    accepts stops there (#2539)."""
    kind, where, form, route, change, time, elem = c
    return elem == "objbuilder" and change == "part" and time == "before"


BUILDER_PANIC = "StringBuilder changed while a for loop is reading the element it is in"


def view_stays(c):
    """Does the change leave the bytes the view covers where they are, with
    the elements the view counted? A view of a list that grows, loses
    elements or is replaced is a view of a buffer the list has left: that
    is the rule of the view (E0370, E0377 with the checker), not the keep
    of the round."""
    kind, where, form, route, change, time, elem = c
    if change in ("clear", "pop", "push", "push_way"):
        return False
    if kind == "growable":
        return change in ("element", "part")
    return True


def default_gap(c):
    """The open issue that holds this cell in a build without the checker, or None."""
    return None


def run_default(ironc, work, c):
    """The same program without `//iron:borrow`: nothing is checked, and a
    unchecked build of it may make no memory error (#2759). It runs to its
    end or is stopped by a panic."""
    tag = "-".join(c)
    path = os.path.join(work, tag + ".iron")
    with open(path, "w") as f:
        f.write(program(*c, marker=False))
    rc, out = sh([ironc, "check", "--borrow-check=off", path], 120)
    if rc != 0:
        if codes(out) == ["E0377"]:
            return tag, "rejected", "E0377", ""
        return tag, "fail", "-", f"check: rc={rc} {codes(out)}"
    exe = os.path.join(work, tag + ".bin")
    rc, out = sh([ironc, "build", "--borrow-check=off", path, "-o", exe], 300)
    if rc != 0:
        return tag, "fail", "ok", f"does not build: {out[-300:]}"
    rc, out = sh(["valgrind", "-q", "--error-exitcode=77", exe], 300)
    try:
        os.remove(exe)
    except OSError:
        pass
    bad = re.search(r"Invalid (read|write)|uninitialised|Invalid free|Mismatched free", out)
    gap = default_gap(c)
    if bad and gap:
        return tag, "gap", "ok", f"#{gap}"
    if bad or rc == 124:
        return tag, "fail", "ok", f"memory error or timeout: {bad.group(0) if bad else 'timeout'}"
    if builder_stops(c):
        if rc in (-6, 134) and BUILDER_PANIC in out:
            return tag, "stop", "ok", ""
        return tag, "fail", "ok", f"a builder added to under its round, and no stop at its pin: rc={rc} {out[-200:]}"
    if rc == 0:
        return tag, "clean", "ok", ""
    if "panic" in out.lower() or rc in (-6, 134):
        return tag, "stop", "ok", ""
    return tag, "fail", "ok", f"ended with {rc}: {out[-200:]}"


def sh(cmd, limit):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=limit, errors="replace")
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return 124, "TIMEOUT"


def codes(text):
    return sorted(set(re.findall(r"error\[(E\d+)\]", text)))


def run_one(ironc, work, c):
    tag = "-".join(c)
    path = os.path.join(work, tag + ".iron")
    with open(path, "w") as f:
        f.write(program(*c))
    verdicts = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = sh([ironc, "check", path] + mode, 120)
        if rc == 0:
            verdicts.append("ok")
        elif codes(out) == ["E0377"]:
            verdicts.append("E0377")
        else:
            return tag, "fail", "-", f"check {' '.join(mode)}: rc={rc} {codes(out)}"
    if len(set(verdicts)) != 1:
        return tag, "fail", "-", f"the three modes differ: {verdicts}"
    gap = known_gap(c)
    if verdicts[0] == "E0377":
        if gap:
            return tag, "fail", "E0377", f"a known gap (#{gap}) is rejected now: take it out of KNOWN_GAPS"
        return tag, "rejected", "E0377", ""
    if must_reject(c):
        return tag, "fail", "ok", "accepted: the loop over a view is not held"
    exe = os.path.join(work, tag + ".bin")
    rc, out = sh([ironc, "build", "--borrow-check=off", path, "-o", exe], 300)
    if rc != 0:
        return tag, "fail", "ok", f"does not build: {out[-300:]}"
    rc, out = sh(["valgrind", "-q", "--error-exitcode=77", exe], 300)
    try:
        os.remove(exe)
    except OSError:
        pass
    bad = re.search(r"Invalid (read|write)|uninitialised|Invalid free|Mismatched free", out)
    if gap:
        if bad:
            return tag, "gap", "ok", f"#{gap}"
        return tag, "fail", "ok", f"a known gap (#{gap}) runs without a memory error now: take it out of KNOWN_GAPS"
    if bad or rc == 124:
        return tag, "fail", "ok", f"memory error or timeout: {bad.group(0) if bad else 'timeout'}"
    if builder_stops(c):
        if rc in (-6, 134) and BUILDER_PANIC in out:
            return tag, "stop", "ok", ""
        return tag, "fail", "ok", f"a builder added to under its round, and no stop at its pin: rc={rc} {out[-200:]}"
    if rc == 0:
        return tag, "clean", "ok", ""
    if "panic" in out.lower() or rc in (-6, 134):
        return tag, "stop", "ok", ""
    return tag, "fail", "ok", f"ended with {rc}: {out[-200:]}"


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, listing, with_plain, report = 4, 1, None, False, False, None
    default_build, elems = False, None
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
        elif args[i] == "--with-plain":
            with_plain = True; i += 1
        elif args[i] == "--list":
            listing = True; i += 1
        elif args[i] == "--default-build":
            default_build = True; i += 1
        elif args[i] == "--elems":
            elems = set(args[i + 1].split(",")); i += 2
        else:
            print(f"unknown argument {args[i]}")
            return 2
    if default_build:
        # Its own count: the cells whose view stays a view of its elements.
        pool = [c for c in cases(with_plain) if view_stays(c) and (not elems or c[6] in elems)]
        todo = [c for n, c in enumerate(pool) if n % stride == 0 and (not only or only in "-".join(c))]
    else:
        todo = [c for n, c in enumerate(cases(with_plain))
                if n % stride == 0 and (not only or only in "-".join(c)) and (not elems or c[6] in elems)]
    if listing:
        for c in todo:
            print("-".join(c))
        return 0
    try:
        subprocess.run(["valgrind", "--version"], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        print("for_view_route_matrix SKIPPED (no valgrind)")
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {"rejected": 0, "clean": 0, "stop": 0, "gap": 0, "fail": 0}
    failed, lines = [], []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        runner = run_default if default_build else run_one
        for tag, status, verdict, detail in ex.map(lambda c: runner(ironc, work, c), todo):
            counts[status] += 1
            lines.append(f"{tag}\t{verdict}\t{status}\t{detail}")
            if status == "fail" and len(failed) < 12:
                failed.append((tag, detail))
    if report:
        with open(report, "w") as f:
            f.write("\n".join(lines) + "\n")
    for tag, detail in failed:
        print(f"FAIL {tag}: {detail}")
    summary = (f'{len(todo)} programs: {counts["rejected"]} rejected, {counts["clean"]} accepted and '
               f'clean, {counts["stop"]} accepted and stopped by a panic, {counts["gap"]} known gaps')
    name = "for_view_default_matrix" if default_build else "for_view_route_matrix"
    if counts["fail"]:
        print(f'FAIL: {name}: {counts["fail"]} of {summary}')
        return 1
    print(f"{name} OK ({summary})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
