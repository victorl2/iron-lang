#!/usr/bin/env python3
"""The matrix of #2547: a view of something an element owns, by how it is reached.

A view pins nothing. A function that is given a list, or a view of one, may
hand back (or take for itself) a view that is not of the list's own buffer
but of something an element owns: the text of a String, a list in the
element, the buffer of a StringBuilder. A change inside the element leaves
the list as it is and gives back what the view reads.

What the element owns (ELEMS):
    text      the element is a String: `p[0].bytes()`
    named     a String in a field: `p[0].name.bytes()`
    inner     the element is a list: `p[0].view()`
    tags      a list in a field: `p[0].tags.view()`
    builder   a StringBuilder in a field: `p[0].sb.bytes()`

Where the list lies (CONTAINERS):
    list      a global list             fixed    a global array of fixed size
    bounded   a global bounded vector   field    a field of a global object
    self      `self.rows`, in a method  varparam a `var` list parameter of the holder

How the view of the part is reached (ROUTES):
    listfn        a function of the list returns it
    viewfn        a function of a view of the list returns it
    viewval       the same, the view of the list bound to a `val` first
    lambda        a lambda bound to a `val` returns it
    inplace       a lambda written and called in place returns it
    fnparam       a function value read out of a global returns it
    method        a method returns it
    iface         a method called through an interface returns it
    skip          the result goes through a function that returns a slice of it
    callee        no view is returned: a function with a view parameter takes the
                  view of the part, runs the change and reads it
    calleelambda  the same in a lambda bound to a `val`
    handed        the same function, given beside the view to a function that calls it
    lambdalambda  the same lambda, called by a second lambda that hands its own view
                  parameter on
    retlambda     a lambda bound to a `val` returns the view of the part to a second
                  lambda, which gives it its own view parameter, runs the change and
                  reads the result (#2898: the parameter is then asked about twice at
                  the change, as the view it is and as a view of a part of it)
    retrebound    the same, the parameter bound to a `val` first
    retslice      the same, a slice of the parameter given
    retinner      the same, the first lambda written inside the second
    retinplace    the same, the first lambda written and called in place
    rethanded     the same, the second lambda given beside the view to a function that
                  calls it
    retnamed      the same with a function in place of the first lambda, and the second
                  lambda reads an element of its parameter before the call
    retfunction   the same with functions in place of both lambdas
    ownlambda     a lambda bound to a `val` that is given nothing takes the view of the
                  part by the name of an array of fixed size or of a bounded vector
                  (of a growable list: E0328, such a lambda may not name what owns
                  one; of a `var` parameter: E0271)
    loop          a `for` loop over the result
    given         the result is given to a function that runs the change and reads it

How the change is made (HOWS): a function called by name, a method, a lambda
called in place, a function value read out of a global, a method called
through an interface. What is changed: `part` (the field is given another
value, the inner list or the builder is added to) and `elem` (the element is
given another value).

Every cell is one program, written twice: the change under the list the
view came from (`break`) and under another list of the same type (`near`).
A break is E0377 with --borrow-check=on and strict and, for the functions
that carry //iron:borrow, without the checker; a near miss is accepted in
the three modes, but where a function value of an origin the code does not
show is called while something it can reach is in use: it may change every
place it can reach (#2376), so the near miss is E0377 too. That is `stored`
(the view is read after the call), and `fnparam` where the list it is given
is a global. A list of `self` or of a `var` parameter is not one it can
reach, and the function itself is read before the call (#3365).

The same one step further (THROUGH, ROUTES2): the function returns a view
of a list in the element, and the view of what an element of that view owns
is taken through it, by the holder (`thruval`, `thruview`), by a callee or
a lambda that is given the returned view (`thrucallee`, `thrucalleeval`,
`thrulambda`, `thruhanded`), by a second function (`thrufn`), or through a
view that is the result of the function on one path only (`thruvar`, a
`var` view that is assigned; `thrumatch`, a view chosen by a `match`;
`thruvarcallee`, the same `var` in a function with a view parameter). Where the
elements of a returned view lie is not known, only that it is under the
list the function was given: a change anywhere under it ends the view.

The test checks the cells of checked() (every element, container and route
with the change made by a named function; every way to make the change for
two elements in a list, an array of fixed size and a `var` parameter), and
builds those of is_run() without the rule: a break must read freed memory
under valgrind, a near miss must run clean. `--full` checks the whole
product (17,760 programs, no runs). Beside the cells,
borrow_accept/view_part_near_misses.iron holds near misses the cells do not
draw (a bounded vector that is added to under a view of a part, a view read
before the change and taken again after it, a lambda called in a lambda
with the change under another list): accepted in the three modes, and it
prints its expected output without a memory error or a leak in a debug and
in a release build.

Usage: view_part_matrix.py IRONC TESTS_DIR [--full] [--show] [--only SUBSTRING]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

# What an element owns: type decls, element type, maker, view type, the part
# of an element expression, the read of a view, and changes of element 0 of
# a container expression X: `part` changes what the element owns, `elem`
# gives the element another value.
ELEMS = {
    "text": dict(decls="", et="String", mk=lambda i: f"name({i})", vt="Bytes",
                 part=lambda e: f"{e}.bytes()", read=lambda v: f'println("{{{v}[0]}}")',
                 changes=dict(elem=lambda x: f"{x}[0] = name(77)")),
    "named": dict(decls="""object Named {
    var name: String
    init(i: Int) { self.name = name(i) }
}
""", et="Named", mk=lambda i: f"Named({i})", vt="Bytes",
                  part=lambda e: f"{e}.name.bytes()", read=lambda v: f'println("{{{v}[0]}}")',
                  changes=dict(part=lambda x: f"{x}[0].name = name(77)",
                               elem=lambda x: f"{x}[0] = Named(77)")),
    "inner": dict(decls="", et="[Int]", mk=lambda i: f"[{i}, 2, 3]", vt="View[Int]",
                  part=lambda e: f"{e}.view()", read=lambda v: f'println("{{{v}[0]}}")',
                  changes=dict(part=lambda x: f"for i in range(400) {{ {x}[0].push(i) }}",
                               elem=lambda x: f"{x}[0] = [7, 8]")),
    "tags": dict(decls="""object Row {
    var tags: [String]
    init(i: Int) { self.tags = [name(i), name(i + 1)] }
}
""", et="Row", mk=lambda i: f"Row({i})", vt="View[String]",
                 part=lambda e: f"{e}.tags.view()", read=lambda v: f"println({v}[0].upper())",
                 changes=dict(part=lambda x: f"for i in range(100) {{ {x}[0].tags.push(name(i)) }}",
                              elem=lambda x: f"{x}[0] = Row(77)")),
    "builder": dict(decls="""object Doc {
    var sb: StringBuilder
    var n: Int
    init(n: Int) {
        self.sb = StringBuilder.with_capacity(8)
        self.sb.push_str("ab")
        self.n = n
    }
}
""", et="Doc", mk=lambda i: f"Doc({i})", vt="Bytes",
                    part=lambda e: f"{e}.sb.bytes()", read=lambda v: f'println("{{{v}[0]}}")',
                    changes=dict(part=lambda x: f'for i in range(400) {{ {x}[0].sb.push_str("more text for the builder") }}',
                                 elem=lambda x: f"{x}[0] = Doc(77)")),
}

# The same one step further (#2547): the function returns a view of a list
# in the element (`vt1`, `part1`), and the view of what an element of THAT
# owns is taken through it (`part`). Where the elements of the returned
# view lie is not known, only that it is under the list that was given.
THROUGH = {
    "tagtext": dict(decls="""object Row {
    var tags: [String]
    init(i: Int) { self.tags = [name(i), name(i + 1)] }
}
""", et="Row", mk=lambda i: f"Row({i})", vt1="View[String]", vt="Bytes",
                    part1=lambda e: f"{e}.tags.view()", part=lambda e: f"{e}.bytes()",
                    read=lambda v: f'println("{{{v}[0]}}")',
                    changes=dict(deep=lambda x: f"{x}[0].tags[0] = name(77)",
                                 part=lambda x: f"{x}[0].tags = [name(77)]",
                                 elem=lambda x: f"{x}[0] = Row(77)")),
    "rowtags": dict(decls="""object Row {
    var tags: [String]
    init(i: Int) { self.tags = [name(i), name(i + 1)] }
}
object Deep {
    var rows: [Row]
    init(i: Int) { self.rows = [Row(i), Row(i + 1)] }
}
""", et="Deep", mk=lambda i: f"Deep({i})", vt1="View[Row]", vt="View[String]",
                    part1=lambda e: f"{e}.rows.view()", part=lambda e: f"{e}.tags.view()",
                    read=lambda v: f"println({v}[0].upper())",
                    changes=dict(deep=lambda x: f"for i in range(100) {{ {x}[0].rows[0].tags.push(name(i)) }}",
                                 part=lambda x: f"{x}[0].rows[0] = Row(77)",
                                 elem=lambda x: f"{x}[0] = Deep(77)")),
    "listtext": dict(decls="", et="[String]", mk=lambda i: f"[name({i}), name({i} + 1)]",
                     vt1="View[String]", vt="Bytes",
                     part1=lambda e: f"{e}.view()", part=lambda e: f"{e}.bytes()",
                     read=lambda v: f'println("{{{v}[0]}}")',
                     changes=dict(deep=lambda x: f"{x}[0][0] = name(77)",
                                  elem=lambda x: f"{x}[0] = [name(77)]")),
}
ELEMS.update(THROUGH)

# Where the list lies: declarations (given element type and maker), the
# type of the list, the expression the holder names it by, the global
# expression a function changes it by, and one of another list.
CONTAINERS = {
    "list": dict(lt=lambda et: f"[{et}]",
                 decls=lambda et, mk: f"var g: [{et}] = [{mk(1)}, {mk(2)}]\nvar o: [{et}] = [{mk(3)}, {mk(4)}]\n",
                 arg="g", glob="g", other="o"),
    "fixed": dict(lt=lambda et: f"[{et}; 2]",
                  decls=lambda et, mk: f"var g: [{et}; 2] = [{mk(1)}, {mk(2)}]\nvar o: [{et}; 2] = [{mk(3)}, {mk(4)}]\n",
                  arg="g", glob="g", other="o"),
    "bounded": dict(lt=lambda et: f"[{et}; <=4]",
                    decls=lambda et, mk: f"var g: [{et}; <=4] = [{mk(1)}, {mk(2)}]\nvar o: [{et}; <=4] = [{mk(3)}, {mk(4)}]\n",
                    arg="g", glob="g", other="o"),
    "field": dict(lt=lambda et: f"[{et}]",
                  decls=lambda et, mk: f"""object Shelf {{
    var rows: [{et}]
    init(i: Int) {{ self.rows = [{mk(1)}, {mk(2)}] }}
}}
var gb = Shelf(1)
var ob = Shelf(3)
""", arg="gb.rows", glob="gb.rows", other="ob.rows"),
    # The holder is a method of the object that has the list.
    "self": dict(lt=lambda et: f"[{et}]", method=True,
                 decls=lambda et, mk: f"var ob = Shelf(3)\n",
                 arg="self.rows", glob="gb.rows", other="ob.rows"),
    # The holder was given the list for a `var` parameter.
    "varparam": dict(lt=lambda et: f"[{et}]", param=True,
                     decls=lambda et, mk: f"var g: [{et}] = [{mk(1)}, {mk(2)}]\nvar o: [{et}] = [{mk(3)}, {mk(4)}]\n",
                     arg="l", glob="g", other="o"),
}

ROUTES = ["listfn", "viewfn", "viewval", "lambda", "inplace", "fnparam", "method", "iface",
          "skip", "callee", "calleelambda", "handed", "lambdalambda", "retlambda", "retrebound", "retslice",
          "retinner", "retinplace", "rethanded", "retnamed", "retfunction", "ownlambda", "loop",
          "given"]
# How the second view is taken through the first (the elements of THROUGH).
ROUTES2 = ["thruval", "thrucallee", "thrucalleeval", "thrulambda", "thruhanded", "thrufn",
           "thruview", "thruvar", "thrumatch", "thruvarcallee"]
HOWS = ["named", "method", "lambda", "stored", "iface"]


def program(elem, cont, route, how, what, kind, marker=True):
    e, c = ELEMS[elem], CONTAINERS[cont]
    et, vt, lt = e["et"], e["vt"], c["lt"](e["et"])
    x = c["glob"] if kind == "break" else c["other"]
    change = e["changes"][what](x)
    part = e["part"]
    arg = c["arg"]
    top = ""
    if how == "named":
        top += f"func chg() {{ {change} }}\n"
        call = "chg()"
    elif how == "method":
        top += f"object Tool {{\n    var k: Int\n    init() {{ self.k = 1 }}\n    func go() {{ {change} }}\n}}\nvar tool = Tool()\n"
        call = "tool.go()"
    elif how == "lambda":
        top += f"func chg() {{ {change} }}\n"
        call = "func() { chg() }()"
    elif how == "stored":
        top += f"func chg() {{ {change} }}\nvar hook: func() -> Void = chg\n"
        call = "hook()"
    elif how == "iface":
        top += (f"interface Change {{\n    func go() -> Void\n}}\nobject Doer impl Change {{\n    var k: Int\n"
                f"    init() {{ self.k = 1 }}\n    func go() -> Void {{ {change} }}\n}}\n"
                f"var doer: Change = Doer()\n")
        call = "doer.go()"
    read = e["read"]
    pre = ""
    if route == "listfn":
        top += f"func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
        body = f"val v = part_of({arg})\n    {call}\n    {read('v')}"
    elif route == "viewfn":
        top += f"func part_of(p: View[{et}]) -> {vt} {{ return {part('p[0]')} }}\n"
        body = f"val v = part_of({arg}.view())\n    {call}\n    {read('v')}"
    elif route == "viewval":
        top += f"func part_of(p: View[{et}]) -> {vt} {{ return {part('p[0]')} }}\n"
        body = f"val r = {arg}.view()\n    val v = part_of(r)\n    {call}\n    {read('v')}"
    elif route == "lambda":
        body = (f"val f = func(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
                f"    val v = f({arg})\n    {call}\n    {read('v')}")
    elif route == "inplace":
        body = (f"val v = func(p: {lt}) -> {vt} {{ return {part('p[0]')} }}({arg})\n"
                f"    {call}\n    {read('v')}")
    elif route == "fnparam":
        top += f"func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
        top += f"var picker: func({lt}) -> {vt} = part_of\n"
        body = f"val v = picker({arg})\n    {call}\n    {read('v')}"
    elif route == "method":
        top += (f"object Picker {{\n    var k: Int\n    init() {{ self.k = 1 }}\n"
                f"    func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n}}\nvar pk = Picker()\n")
        body = f"val v = pk.part_of({arg})\n    {call}\n    {read('v')}"
    elif route == "iface":
        top += (f"interface Pick {{\n    func part_of(p: {lt}) -> {vt}\n}}\n"
                f"object Picker impl Pick {{\n    var k: Int\n    init() {{ self.k = 1 }}\n"
                f"    func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n}}\nvar pk: Pick = Picker()\n")
        body = f"val v = pk.part_of({arg})\n    {call}\n    {read('v')}"
    elif route == "skip":
        top += f"func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
        top += f"func skip(b: {vt}) -> {vt} {{ return b.slice(0, b.len()) }}\n"
        body = f"val v = skip(part_of({arg}))\n    {call}\n    {read('v')}"
    elif route == "callee":
        # No view is returned: the callee takes the view of a part of an
        # element of its view parameter and reads it after the change.
        top += (f"func uses(q: View[{et}]) {{\n    val b = {part('q[0]')}\n    {call}\n"
                f"    {read('b')}\n}}\n")
        body = f"uses({arg}.view())"
    elif route == "calleelambda":
        body = (f"val f = func(q: View[{et}]) {{\n    val b = {part('q[0]')}\n    {call}\n"
                f"    {read('b')}\n    }}\n    f({arg}.view())")
    elif route == "handed":
        # The same function, given beside the view to one that calls it.
        top += (f"func uses(q: View[{et}]) {{\n    val b = {part('q[0]')}\n    {call}\n"
                f"    {read('b')}\n}}\n"
                f"func apply(v: View[{et}], f: func(View[{et}]) -> Void) {{ f(v) }}\n")
        body = f"apply({arg}.view(), uses)"
    elif route == "lambdalambda":
        # The view parameter of the lambda that takes the view is the view
        # parameter of the lambda that calls it.
        body = (f"val f = func(q: View[{et}]) {{\n    val b = {part('q[0]')}\n    {call}\n"
                f"    {read('b')}\n    }}\n    val k = func(q2: View[{et}]) {{ f(q2) }}\n"
                f"    k({arg}.view())")
    elif route in ("retlambda", "retrebound", "retslice", "retinner", "retinplace",
                   "rethanded", "retnamed", "retfunction"):
        # A view of a part comes back to a function or a lambda that gave
        # its own view parameter: that parameter is the origin of two
        # values, the view it is and a view of a part of it (#2898).
        ret = f"func(q: View[{et}]) -> {vt} {{ return {part('q[0]')} }}"
        first = f"val f = {ret}\n    "
        inner, taken, given = "", "f(q2)", "q2"
        if route == "retrebound":
            inner, taken = "val r = q2\n        ", "f(r)"
        elif route == "retslice":
            taken = "f(q2.slice(0, 2))"
        elif route == "retinner":
            first, inner = "", f"val f = {ret}\n        "
        elif route == "retinplace":
            first, taken = "", f"{ret}(q2)"
        elif route in ("retnamed", "retfunction"):
            top += f"func part_of(q: View[{et}]) -> {vt} {{ return {part('q[0]')} }}\n"
            first, taken = "", "part_of(q2)"
            inner = f"val seen = {part('q2[1]')}\n        {read('seen')}\n        "
        steps = f"{inner}val b = {taken}\n        {call}\n        {read('b')}"
        if route == "retfunction":
            top += f"func keeps(q2: View[{et}]) {{\n        {steps}\n}}\n"
            body = f"keeps({arg}.view())"
        else:
            body = f"{first}val k = func(q2: View[{et}]) {{\n        {steps}\n    }}\n    "
            if route == "rethanded":
                top += f"func apply(v: View[{et}], f: func(View[{et}]) -> Void) {{ f(v) }}\n"
                body += f"apply({arg}.view(), k)"
            else:
                body += f"k({arg}.view())"
    elif route == "ownlambda":
        # Nothing is held where the lambda is called: the view is taken in it.
        body = (f"val k = func() {{\n    val b = {part(arg + '[0]')}\n    {call}\n"
                f"    {read('b')}\n    }}\n    k()")
    elif route in ROUTES2:
        vt1, part1 = e["vt1"], e["part1"]
        top += f"func part_of(p: {lt}) -> {vt1} {{ return {part1('p[0]')} }}\n"
        uses = (f"func uses(q: {vt1}) {{\n    val b = {part('q[0]')}\n    {call}\n"
                f"    {read('b')}\n}}\n")
        if route == "thruval":
            body = f"val r = part_of({arg})\n    val b = {part('r[0]')}\n    {call}\n    {read('b')}"
        elif route == "thrucallee":
            top += uses
            body = f"uses(part_of({arg}))"
        elif route == "thrucalleeval":
            top += uses
            body = f"val r = part_of({arg})\n    uses(r)"
        elif route == "thrulambda":
            body = (f"val f = func(q: {vt1}) {{\n    val b = {part('q[0]')}\n    {call}\n"
                    f"    {read('b')}\n    }}\n    f(part_of({arg}))")
        elif route == "thruhanded":
            top += uses + f"func apply(v: {vt1}, f: func({vt1}) -> Void) {{ f(v) }}\n"
            body = f"apply(part_of({arg}), uses)"
        elif route == "thrufn":
            top += f"func second(q: {vt1}) -> {vt} {{ return {part('q[0]')} }}\n"
            body = f"val b = second(part_of({arg}))\n    {call}\n    {read('b')}"
        elif route == "thruview":
            top += f"func part_of_view(p: View[{et}]) -> {vt1} {{ return {part1('p[0]')} }}\n"
            body = (f"val r = part_of_view({arg}.view())\n    val b = {part('r[0]')}\n    {call}\n"
                    f"    {read('b')}")
        elif route in ("thruvar", "thrumatch", "thruvarcallee"):
            # The first view has two origins: the result of the function on
            # one path, a view the code names on the other (of the list that
            # is not changed).
            top += "func yes() -> Bool { return true }\n"
            still = c["other"] if kind == "break" else c["glob"]
            if route == "thruvar":
                plain = part1((c["other"] if kind == "break" else arg) + "[0]")
                body = (f"var r = {plain}\n    if yes() {{ r = part_of({arg}) }}\n"
                        f"    val b = {part('r[0]')}\n    {call}\n    {read('b')}")
            elif route == "thrumatch":
                plain = part1((c["other"] if kind == "break" else arg) + "[0]")
                body = (f"val n = 1\n    val r = match n {{\n        1 -> part_of({arg})\n"
                        f"        else -> {plain}\n    }}\n"
                        f"    val b = {part('r[0]')}\n    {call}\n    {read('b')}")
            else:
                top += (f"func part_of_view(p: View[{et}]) -> {vt1} {{ return {part1('p[0]')} }}\n"
                        f"func holdv(q: View[{et}]) {{\n    var r = {part1(still + '[0]')}\n"
                        f"    if yes() {{ r = part_of_view(q) }}\n    val b = {part('r[0]')}\n"
                        f"    {call}\n    {read('b')}\n}}\n")
                body = f"holdv({arg}.view())"
    elif route == "loop":
        top += f"func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
        body = f"for b in part_of({arg}) {{\n        {call}\n        println(\"{{b}}\")\n    }}"
        if elem == "tags":
            body = f"for b in part_of({arg}) {{\n        {call}\n        println(b.upper())\n    }}"
    elif route == "given":
        top += f"func part_of(p: {lt}) -> {vt} {{ return {part('p[0]')} }}\n"
        if how == "named":
            top += f"func show(v: {vt}, f: func() -> Void) {{\n    f()\n    {read('v')}\n}}\n"
            body = f"show(part_of({arg}), chg)"
        else:
            top += f"func show(v: {vt}) {{\n    {call}\n    {read('v')}\n}}\n"
            body = f"show(part_of({arg}))"
    else:
        raise ValueError(route)
    mark = "//iron:borrow\n" if marker else ""
    decls = NAME + e["decls"]
    if c.get("method"):
        holder = (f"object Shelf {{\n    var rows: [{et}]\n    init(i: Int) {{ self.rows = [{e['mk'](1)}, {e['mk'](2)}] }}\n"
                  f"    {mark}    func hold() {{\n    {body}\n    }}\n}}\n")
        return (decls + "var gb = Shelf(1)\n" + c["decls"](et, e["mk"]) + top + holder +
                f"{mark}func main() {{ gb.hold() }}\n")
    if c.get("param"):
        return (decls + c["decls"](et, e["mk"]) + top +
                f"{mark}func hold(var l: {lt}) {{\n    {body}\n}}\n{mark}func main() {{ hold(g) }}\n")
    return decls + c["decls"](et, e["mk"]) + top + f"{mark}func main() {{\n    {body}\n}}\n"


def all_cells():
    for elem in ELEMS:
        for cont in CONTAINERS:
            for route in (ROUTES2 if elem in THROUGH else ROUTES):
                for how in HOWS:
                    for what in ELEMS[elem]["changes"]:
                        for kind in ("break", "near"):
                            yield (elem, cont, route, how, what, kind)


def checked(cell):
    elem, cont, route, how, what, kind = cell
    if how == "named":
        return True
    return (elem in ("named", "tagtext") and cont in ("list", "fixed", "varparam") and
            what == list(ELEMS[elem]["changes"])[0])


def is_run(cell):
    elem, cont, route, how, what, kind = cell
    return (how == "named" and what == list(ELEMS[elem]["changes"])[0] and
            (route in ("listfn", "calleelambda", "handed", "lambdalambda", "retlambda",
                       "rethanded", "thruval",
                       "thrucallee", "thruvar", "thruvarcallee") or (route == "ownlambda" and cont == "fixed") or
             (route == "fnparam" and cont in ("self", "varparam"))))


def expected(cell):
    elem, cont, route, how, what, kind = cell
    if route == "ownlambda" and cont not in ("fixed", "bounded"):
        # Not a view question: a lambda bound to a `val` may not name what
        # owns a growable list, nor a `var` parameter.
        return "capture"
    if kind == "break" or how == "stored" or (route == "fnparam" and cont not in ("self", "varparam")):
        return "E0377"
    return "accept"


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return 124, "timeout"


def observe(ironc, work, cell, runs):
    """A failure of the cell, or None."""
    name = "_".join(cell)
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(program(*cell))
    verdicts = []
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        if rc == 124:
            return f"{name}: timeout"
        verdicts.append("accept" if rc == 0 else
                        "+".join(sorted(set(re.findall(r"error\[(E\d+)\]", out)))) or f"rc={rc}")
    if len(set(verdicts)) != 1:
        return f"{name}: the modes differ: " + " / ".join(verdicts)
    want = expected(cell)
    if want == "capture":
        # E0328 or E0271, whatever else is said.
        if "E0328" in verdicts[0] or "E0271" in verdicts[0]:
            return None
        return f"{name}: {verdicts[0]}, expected E0328 or E0271"
    if verdicts[0] != want:
        return f"{name}: {verdicts[0]}, expected {want}"
    if not runs:
        return None
    # Built without the rule: no marker.
    bare = os.path.join(work, name + "_bare.iron")
    with open(bare, "w") as f:
        f.write(program(*cell, marker=False))
    rc, out = run([ironc, "build", "--no-borrow-check", bare, "-o", name + ".bin"], work)
    if rc != 0:
        return f"{name}: does not build without the rule:\n{out[:2000]}"
    rc, out = run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, name + ".bin")],
                  work)
    fails = bool(re.search(r"Invalid (read|write)", out)) or rc != 0
    if cell[-1] == "break" and not fails:
        return f"{name}: rejected, and runs clean without the rule"
    if cell[-1] == "near" and fails:
        return f"{name}: a near miss that is wrong at run time\n{out[:2000]}"
    return None


def near_misses(ironc, tests, work, name="view_part_near_misses"):
    """An accepted fixture: a list of failures."""
    path = os.path.join(tests, "integration", "borrow_accept", name + ".iron")
    if not os.path.isfile(path):
        return [f"missing fixture: {path}"]
    with open(path[:-len(".iron")] + ".expected") as f:
        expected_out = f.read()
    for mode in (["--borrow-check=off"], ["--borrow-check=on"], ["--borrow-check=strict"]):
        rc, out = run([ironc, "check", path] + mode, work)
        if rc != 0:
            return [f"near misses rejected ({' '.join(mode) or 'default'}):\n{out[:2000]}"]
    for flavor in ([], ["--release"]):
        what = " ".join(flavor) or "default"
        rc, out = run([ironc, "build", "--borrow-check=off"] + flavor + [path, "-o", "near.bin"], work)
        if rc != 0:
            return [f"near misses do not build ({what}):\n{out[:2000]}"]
        p = subprocess.run(["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
                            "--errors-for-leak-kinds=definite", os.path.join(work, "near.bin")],
                           cwd=work, capture_output=True, text=True, timeout=600)
        if p.returncode != 0 or p.stderr:
            return [f"near misses: memory error, leak or failure ({what}, exit "
                    f"{p.returncode}):\n{p.stderr[:2000]}"]
        if p.stdout != expected_out:
            return [f"near misses: unexpected output ({what}):\n{p.stdout}"]
    return []


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc = os.path.abspath(sys.argv[1])
    tests = os.path.abspath(sys.argv[2])
    full = "--full" in sys.argv
    only = sys.argv[sys.argv.index("--only") + 1] if "--only" in sys.argv else ""
    cells = [c for c in all_cells() if (full or checked(c)) and only in "_".join(c)]
    if "--show" in sys.argv:
        for c in cells:
            print("_".join(c), expected(c), "run" if is_run(c) else "")
        return 0
    valgrind = shutil.which("valgrind") is not None
    if not valgrind and not full:
        print("view_part_matrix SKIPPED (no valgrind)")
        return 0
    with tempfile.TemporaryDirectory() as work:
        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            results = list(pool.map(
                lambda c: observe(ironc, work, c, valgrind and not full and is_run(c)), cells))
        failures = [r for r in results if r]
        if valgrind and not full and not only:
            failures += near_misses(ironc, tests, work)
    for f in failures:
        print("FAIL: " + f)
    if failures:
        return 1
    rejected = sum(1 for c in cells if expected(c) != "accept")
    ran = sum(1 for c in cells if not full and is_run(c))
    near = "; near misses clean" if valgrind and not full and not only else ""
    print(f"view_part_matrix OK ({len(cells)} cells: {rejected} rejected, "
          f"{len(cells) - rejected} accepted; {ran} run under valgrind{near})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
