#!/usr/bin/env python3
"""Writes the programs of this directory and their expected output (#2546).

A library and the program that links it are two builds. Each program here
reads an element of a list of interface values (the variable of a `for`
loop, the binding of an arm of a type match, a value lent to a call) on one
side of that boundary while the other side changes or replaces the element.
The matrix is kinds of list by readers by changes:

    lists     [Order] (an implementor that lies in the interface value and
              one kept in its column, both own memory), [Solo] (one
              implementor), [Num] (plain numbers), [Order?], [Order; 2],
              a list in a field of an object of the program
    readers   the loop variable, an arm that runs the change, an arm
              entered after the change, a view of the bytes of a String of
              the variable, a value lent to a function, the variables of
              two nested loops
    changes   a method that changes the element where it is, called by
              position; an assignment of the same implementor and of
              another one; the element given to a `var` parameter that
              changes or replaces it; the same on another element

`wares` only changes elements (it has no loop, no arm and lends nothing by
value) and `walks` only reads them (it assigns nothing), so neither build
sees in its own code what the other does.

The expected output of a program is what it prints when the library's
source and the program are built as one program:

    generate.py                 writes the programs
    generate.py --expected IRONC   and their .expected files
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ORDERS = "[Limit(name(1)), Market(name(2)), Limit(name(3)), Market(name(4))]"

# (label, statement) with {xs} the list and {i} the position of the round.
ORDER_CHANGES = [
    ("method", "bump({xs}, {i})"),
    ("other implementor", "cancel({xs}, {i})"),
    ("same implementor", "renew({xs}, {i})"),
    ("var parameter changed", "tweak({xs}[{i}])"),
    ("var parameter replaced", "put({xs}[{i}])"),
    ("method, another element", "bump({xs}, 3 - {i})"),
    ("other implementor, another element", "cancel({xs}, 3 - {i})"),
    ("same implementor, another element", "renew({xs}, 3 - {i})"),
]
ARMS = """        match x {{
            Limit(l) -> {{
{pre}                println("limit {{l.tag}}")
            }}
            Market(m) -> {{
{pre}                println("market {{m.tag}} {{m.pts.len()}} {{m.a}}")
            }}
        }}
"""


def loops(changes, body, decl="    var os: [Order] = " + ORDERS, xs="os", after=True):
    out = ["func main() {"]
    for n, (label, change) in enumerate(changes):
        out.append('    println("-- %s")' % label)
        out.append("    if true {")
        out.append("    " + decl)
        out.append("        var i = 0")
        out.append("        for x in %s {" % xs)
        out.append(body(change.format(xs=xs, i="i")).rstrip("\n"))
        out.append("            i += 1")
        out.append("        }")
        if after:
            out.append("        for x in %s { println(x.label()) }" % xs)
        out.append("    }")
    out.append("}")
    return "\n".join(out) + "\n"


def programs():
    p = {}
    p["wares_issue"] = """-- The program of #2546.
func main() {
    var os: [Order] = [Limit(name(1)), Market(name(2))]
    var i = 0
    for x in os {
        bump(os, i)
        println(x.label())
        i += 1
    }
}
"""
    p["wares_for_variable"] = loops(
        ORDER_CHANGES, lambda c: "            %s\n            println(x.label())\n" % c)
    p["wares_arm"] = loops(
        ORDER_CHANGES,
        lambda c: ARMS.format(pre="                %s\n" % c)
        + "            println(x.label())\n")
    p["wares_arm_entered_later"] = loops(
        ORDER_CHANGES, lambda c: "            %s\n" % c + ARMS.format(pre=""), after=False)
    # A view of a part of the variable (#2505), made in the arm before the
    # library changes or replaces the element and read after it.
    p["wares_view_of_part"] = loops(
        ORDER_CHANGES,
        lambda c: """        match x {{
            Limit(l) -> {{
                val b = l.tag.bytes()
                {c}
                println("limit {{b.to_string()}}")
            }}
            Market(m) -> {{
                val b = m.tag.bytes()
                {c}
                println("market {{b.to_string()}}")
            }}
        }}
""".format(c=c) + "            println(x.label())\n")
    p["wares_nested_loops"] = loops(
        ORDER_CHANGES[:3],
        lambda c: "            var j = 0\n            for y in os {\n"
                  "                if i == j { %s }\n" % c.replace(" i)", " j)")
                  + '                println("{x.label()} / {y.label()}")\n'
                  "                j += 1\n            }\n", after=False)
    p["wares_field_of_object"] = (
        "object Desk {\n    var orders: [Order]\n"
        "    init(orders: [Order]) { self.orders = orders.copy() }\n}\n"
        + loops(ORDER_CHANGES,
                lambda c: "            %s\n" % c + ARMS.format(pre="                %s\n" % c)
                + "            println(x.label())\n",
                decl="    var d = Desk(%s)" % ORDERS, xs="d.orders"))
    p["wares_one_implementor"] = loops(
        [("method", "sbump({xs}, {i})"), ("replaced", "srenew({xs}, {i})"),
         ("var parameter changed", "stweak({xs}[{i}])")],
        lambda c: "            match x {\n                Only(o) -> {\n"
                  "                    %s\n" % c
                  + '                    println("only {o.tag}")\n                }\n            }\n'
                  "            %s\n            println(x.label())\n" % c,
        decl="    var os: [Solo] = [Only(name(1)), Only(name(2)), Only(name(3)), Only(name(4))]")
    p["wares_plain_numbers"] = loops(
        [("method", "nadd({xs}, {i})"), ("small implementor", "none({xs}, {i})"),
         ("large implementor", "nsix({xs}, {i})"),
         ("method, another element", "nadd({xs}, 3 - {i})"),
         ("small implementor, another element", "none({xs}, 3 - {i})"),
         ("large implementor, another element", "nsix({xs}, 3 - {i})")],
        lambda c: "            match x {\n                One(o) -> {\n"
                  "                    %s\n" % c
                  + '                    println("one {o.v}")\n                }\n'
                  "                Six(s) -> {\n                    %s\n" % c
                  + '                    println("six {s.a} {s.f}")\n                }\n            }\n'
                  "            %s\n" % c
                  + '            println("{x.total()}")\n',
        decl="    var os: [Num] = [One(1), Six(2), One(3), Six(4)]", after=False)
    p["wares_optionals"] = loops(
        [("replaced", "ocancel({xs}, {i})"), ("null", "onull({xs}, {i})")],
        lambda c: "            match x {\n                Limit(l) -> {\n                    %s\n" % c
                  + '                    println("limit {l.tag}")\n                }\n'
                  "                Market(m) -> {\n                    %s\n" % c
                  + '                    println("market {m.tag} {m.pts.len()}")\n                }\n'
                  '                else -> println("none")\n            }\n',
        decl="    var os: [Order?] = [Limit(name(1)), null, Market(name(3))]", after=False)
    p["wares_fixed_array"] = loops(
        [("method", "fbump({xs}, {i})"), ("replaced", "fcancel({xs}, {i})")],
        lambda c: ARMS.format(pre="                %s\n" % c) + "            println(x.label())\n",
        decl="    var os: [Order; 2] = [Limit(name(1)), Market(name(2))]")
    held = ["var os: [Order] = " + ORDERS]
    calls = []
    # A method that writes inside the list of a value while a call reads
    # the value by value stops the program within one build (#2384), and
    # across the boundary the call is given a copy (#3098,
    # wares_lent_list_copied below), so the methods here change the value
    # and leave its list.
    lent_changes = [(label, change.replace("bump(", "relabel(").replace("tweak(", "retweak("))
                    for label, change in ORDER_CHANGES[:5]]
    for n, (label, change) in enumerate(lent_changes):
        c = change.format(xs="os", i="at")
        held.append("func lent%d(o: Order, at: Int) {\n    %s\n    println(o.label())\n}" % (n, c))
        held.append("func matched%d(o: Order, at: Int) {\n    match o {\n        Limit(l) -> {\n"
                    "            %s\n            println(\"limit {l.tag}\")\n        }\n"
                    "        Market(m) -> {\n            %s\n"
                    "            println(\"market {m.tag} {m.pts.len()} {m.a}\")\n        }\n    }\n}" % (n, c, c))
        calls.append('    println("-- %s")\n    lent%d(os[0], 0)\n    lent%d(os[1], 1)\n'
                     "    matched%d(os[2], 2)\n    matched%d(os[3], 3)\n"
                     "    for x in os { println(x.label()) }" % (label, n, n, n, n))
    p["wares_lent_to_a_call"] = "\n".join(held) + "\nfunc main() {\n" + "\n".join(calls) + "\n}\n"
    p["wares_and_the_program_changes"] = (
        "-- The library changes the element where it is and the program's own\n"
        "-- function replaces it in the same round (the last note of #2546).\n"
        "func mine(var xs: [Order], i: Int) { xs[i] = Market(name(900 + i)) }\n"
        "func grown(var xs: [Order], i: Int) { xs[i].grow(90 + i) }\n"
        + loops(ORDER_CHANGES[:3],
                lambda c: ARMS.format(pre="                %s\n" % c
                                      + '                println(x.label())\n'
                                      "                grown(os, i)\n"
                                      '                println(x.label())\n'
                                      "                mine(os, i)\n")
                + "            println(x.label())\n            %s\n            println(x.label())\n" % c))
    p["wares_stops_pop"] = """-- A library takes an element out of the list the program loops over: the
-- pin of the loop stops it, as it does within one build.
func main() {
    var os: [Order] = [Limit(name(1)), Market(name(2))]
    for x in os {
        println(x.label())
        drop_last(os)
        println(x.label())
    }
}
"""
    p["wares_lent_list_copied"] = """-- A library's method writes inside the list of a value that a call of the
-- program reads by value. What a library does is not seen from the program,
-- so the call is given a copy and reads the value as it was (#3098). Within
-- one build, where nothing takes a lock, it is stopped (#2384).
var os: [Order] = [Limit(name(1)), Market(name(2))]
func lent(o: Order, at: Int) {
    println(o.label())
    bump(os, at)
    println(o.label())
}
func main() {
    lent(os[0], 0)
    lent(os[1], 1)
}
"""
    p["walks_lent_list_copied"] = """-- A method run by a function of the program writes inside the list of a
-- value that a call of the library reads by value: the call is given a copy
-- and reads the value as it was (#3098).
var os: [Order] = [Limit(name(1)), Market(name(2))]
func first() { os[0].grow(40) }
func second() { os[1].grow(41) }
func main() {
    show(os[0], first)
    show(os[1], second)
}
"""
    p["walks_lent_list_copied_by_the_library"] = """-- The same where the library itself gives the element by value.
var os: [Order] = [Market(name(1)), Limit(name(2))]
func first() { os[0].grow(40) }
func main() {
    relay(os, first)
}
"""
    walk_changes = [
        ("method", "os[i].grow(40 + i)"),
        ("other implementor", "os[i] = Market(name(700 + i))"),
        ("same implementor", "os[i] = Limit(name(800 + i))"),
        ("var parameter changed", "grown(os[i], i)"),
        ("method, another element", "os[3 - i].grow(40 + i)"),
        ("other implementor, another element", "os[3 - i] = Market(name(700 + i))"),
        ("same implementor, another element", "os[3 - i] = Limit(name(800 + i))"),
    ]
    for reader in ("each", "each_match"):
        src = ["var os: [Order] = []", "func grown(var o: Order, i: Int) { o.grow(60 + i) }"]
        main = ["func main() {"]
        for n, (label, change) in enumerate(walk_changes):
            src.append("func change%d(i: Int) { %s }" % (n, change))
            main.append('    println("-- %s")' % label)
            main.append("    os = " + ORDERS)
            main.append("    %s(os, change%d)" % (reader, n))
            main.append("    for x in os { println(x.label()) }")
        p["walks_" + ("for_variable" if reader == "each" else "arm")] = \
            "\n".join(src + main) + "\n}\n"
    src = ["var os: [Order] = []", "func grown(var o: Order, i: Int) { o.grow(60 + i) }"]
    main = ["func main() {"]
    for n, (label, change) in enumerate(walk_changes[:4]):
        src.append("func change%d() { %s }" % (n, change.replace("3 - i", "1").replace("[i]", "[0]")
                                               .replace("+ i", "+ 0").replace(", i)", ", 0)")))
        main.append('    println("-- %s")' % label)
        main.append("    os = " + ORDERS)
        main.append("    show(os[0], change%d)" % n)
        main.append("    relay(os, change%d)" % n)
        main.append("    relay_match(os, change%d)" % n)
        main.append("    for x in os { println(x.label()) }")
    p["walks_lent_to_a_call"] = "\n".join(src + main) + "\n}\n"
    return p


def main():
    progs = programs()
    for name, text in progs.items():
        with open(os.path.join(HERE, name + ".iron"), "w") as f:
            f.write(text)
    if len(sys.argv) == 3 and sys.argv[1] == "--expected":
        ironc = sys.argv[2]
        work = os.path.join(HERE, ".expected-work")
        os.makedirs(work, exist_ok=True)
        for name, text in progs.items():
            # (what one build stops and the boundary copies is written by hand)
            if "stops" in name or "copied" in name:
                continue
            lib = name.split("_")[0]
            src = open(os.path.join(HERE, lib, "src", "lib.iron")).read()
            one = os.path.join(work, name + "_one.iron")
            with open(one, "w") as f:
                f.write(src + text)
            subprocess.run([ironc, "build", "--borrow-check=off", one, "-o", os.path.join(work, name)],
                           cwd=work, check=True, capture_output=True, timeout=600)
            r = subprocess.run(["valgrind", "-q", "--error-exitcode=77", os.path.join(work, name)],
                               capture_output=True, text=True, timeout=600)
            if r.returncode != 0 or r.stderr.strip():
                sys.exit("the one-source build of %s fails: %s" % (name, r.stderr[:400]))
            with open(os.path.join(HERE, name + ".expected"), "w") as f:
                f.write(r.stdout)
        subprocess.run(["rm", "-rf", work], check=True)
    print("%d programs" % len(progs))


if __name__ == "__main__":
    main()
