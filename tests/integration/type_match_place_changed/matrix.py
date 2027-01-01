#!/usr/bin/env python3
"""A type match on a place that is not a local variable, whose arm changes the
matched value where it lies and then reads its binding (#2584).

The match is lent the value when an implementor cannot be copied, and the arm
reads the bytes as they were: a connection that was closed is shown as open.
The matrix is the kinds of place by the ways to change what is in it.

  stale   the checker refuses it (E0377) in every mode. Built with
          --no-borrow-check it prints the binding as it was beside the place
          as it is, which is what the error is for.
  may     the change reaches the value by another reference: refused where the
          checker is on, accepted with --borrow-check=off.
  ok      accepted in every mode, and prints what is expected.

Usage: matrix.py IRONC WORK_DIR [-j N] [--only TEXT]
"""
import argparse
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = """
nocopy object Conn {
    var open: Bool
    init() { self.open = true }
    func close() { self.open = false }
    readonly func usable() -> Bool { return self.open }
}
interface Link {
    readonly func usable() -> Bool
    func close()
}
object Tcp impl Link {
    var c: Conn
    init() { self.c = Conn() }
    readonly func usable() -> Bool { return self.c.usable() }
    func close() { self.c.close() }
}
object Flag impl Link {
    var on: Bool
    init() { self.on = true }
    readonly func usable() -> Bool { return self.on }
    func close() { self.on = false }
}
object Rows impl Link {
    var on: Bool
    var ns: [Int]
    init() { self.on = true  self.ns = [1] }
    readonly func usable() -> Bool { return self.on and self.ns[0] == 1 }
    func close() { self.on = false  self.ns[0] = 0 }
}
object Holder {
    var l: Link
    var n: Int
    init() { self.l = Tcp()  self.n = 0 }
    func shut() { self.l.close() }
    func bump() { self.n += 1 }
}
func shut(var l: Link) { l.close() }
func shutDeep(var l: Link) { shut(l) }
func swap(var l: Link) { l = Tcp() }
func swapDeep(var l: Link) { swap(l) }
func look(l: Link) -> Bool { return l.usable() }
func run(f: func() -> Void) { f() }
func ask(f: func() -> Bool) -> Bool { return f() }
"""

# name: (declarations beside main, lines before the match, the place)
PLACES = {
    "element": ("", "var xs: [Link] = [Tcp(), Tcp()]", "xs[0]"),
    "element_at_val": ("", "var xs: [Link] = [Tcp(), Tcp()]\n    val i = 1", "xs[i]"),
    "fixed_array": ("", "var xs: [Link; 2] = [Tcp(), Tcp()]", "xs[1]"),
    "field": ("", "var h = Holder()", "h.l"),
    "field_of_element": ("", "var hs: [Holder] = [Holder()]", "hs[0].l"),
    "field_of_handle": ("", "val h = shared Holder()", "h.l"),
    "global": ("var g: Link = Tcp()\n", "", "g"),
    "field_of_global": ("var gh: Holder = Holder()\n", "", "gh.l"),
    "global_element": ("var gs: [Link] = [Tcp()]\n", "", "gs[0]"),
}

# name: (verdict, the arm; P the place, the arm prints "binding place")
SHOW = 'println("{t.usable()} {P.usable()}")'
CHANGES = {
    "method": ("stale", f"P.close()\n{SHOW}"),
    "var_parameter": ("stale", f"shut(P)\n{SHOW}"),
    "var_parameter_deep": ("stale", f"shutDeep(P)\n{SHOW}"),
    "narrowed_method": ("stale", f"if P is Tcp {{ P.close() }}\n{SHOW}"),
    "one_branch": ("stale", f"if P.usable() {{ P.close() }}\n{SHOW}"),
    "lambda": ("stale", f"run(func() {{ P.close() }})\n{SHOW}"),
    "read_by_lambda": ("stale", "P.close()\nval was = ask(func() -> Bool { return t.usable() })\n"
                                'println("{was} {P.usable()}")'),
    "read_as_argument": ("stale", 'P.close()\nprintln("{look(t)} {P.usable()}")'),
    "changed_then_replaced": ("stale", 'P.close()\nval was = P.usable()\nP = Tcp()\n'
                                       'println("{t.usable()} {was}")'),
    "later_round": ("stale", 'var k = 0\nwhile k < 2 {\n    if k == 1 { println("{t.usable()} {P.usable()}") }\n'
                             "    P.close()\n    k += 1\n}"),
    "read_first": ("ok", 'val was = t.usable()\nP.close()\nprintln("{was} {P.usable()}")', "true false"),
    "not_read_again": ("ok", 'if t.usable() { P.close() }\nprintln("{P.usable()}")', "false"),
    "other_branch": ("ok", 'if t.usable() { println("{t.usable()}") } else { P.close() }', "true"),
    "replaced": ("ok", f"P = Tcp()\n{SHOW}", "true true"),
    "replaced_by_callee": ("ok", f"swap(P)\n{SHOW}", "true true"),
    "replaced_by_callee_deep": ("ok", f"swapDeep(P)\n{SHOW}", "true true"),
    "replaced_then_changed": ("ok", f"P = Tcp()\nP.close()\n{SHOW}", "true false"),
    "another_variable": ("ok", f"var o: Link = Tcp()\no.close()\nshut(o)\n{SHOW}", "true true"),
    "only_read": ("ok", f"look(P)\n{SHOW}", "true true"),
}

# Programs that are no cell: (verdict, declarations, body of main, output)
SINGLE = {
    "issue": ("stale", "", """var xs: [Link] = []
    xs.push(Tcp())
    match xs[0] {
        Tcp(t) -> { xs[0].close()  println("{t.usable()} {xs[0].usable()}") }
        else -> {}
    }""", None),
    "get": ("stale", "", """var xs: [Link] = [Tcp()]
    match xs.get(0) {
        Tcp(t) -> { xs[0].close()  println("{t.usable()} {xs[0].usable()}") }
        else -> {}
    }""", None),
    "self_field": ("stale", """object Farm {
    var one: Link
    init() { self.one = Tcp() }
    func stop() { self.one.close() }
    func tick() {
        match self.one {
            Tcp(t) -> { self.stop()  println("{t.usable()} {self.one.usable()}") }
            else -> {}
        }
    }
}
""", "var f = Farm()\n    f.tick()", None),
    "self_element": ("stale", """object Farm {
    var all: [Link]
    init() { self.all = [Tcp()] }
    func stop(i: Int) { self.all[i].close() }
    func tick(i: Int) {
        match self.all[i] {
            Tcp(t) -> { self.stop(i)  println("{t.usable()} {self.all[i].usable()}") }
            else -> {}
        }
    }
}
""", "var f = Farm()\n    f.tick(0)", None),
    "grown_and_changed": ("stale", """object Farm {
    var all: [Link]
    init() { self.all = [Tcp()] }
    func stop(grow: Bool) {
        if grow { self.all.push(Tcp()) }
        self.all[0].close()
    }
    func tick() {
        match self.all[0] {
            Tcp(t) -> { self.stop(false)  println("{t.usable()} {self.all[0].usable()}") }
            else -> {}
        }
    }
}
""", "var f = Farm()\n    f.tick()", None),
    "global_by_callee": ("stale", "var g: Link = Tcp()\nfunc stop() { g.close() }\n", """match g {
        Tcp(t) -> { stop()  println("{t.usable()} {g.usable()}") }
        else -> {}
    }""", None),
    "pointer": ("stale", "", """var h = Holder()
    match h.l {
        Tcp(t) -> {
            val p: *Tcp = t
            h.l.close()
            println("{p.usable()} {h.l.usable()}")
        }
        else -> {}
    }""", None),
    # A list is shared between the copy of the bytes and the value.
    "copyable_with_a_list": ("stale", "", """var xs: [Link] = [Rows()]
    match xs[0] {
        Rows(r) -> { xs[0].close()  println("{r.on} {xs[0].usable()}") }
        else -> {}
    }""", None),
    "part_of_an_arm": ("stale", """interface Outer {
    func stop()
    readonly func usable() -> Bool
}
object Wrap impl Outer {
    var inner: Link
    init() { self.inner = Tcp() }
    func stop() { self.inner.close() }
    readonly func usable() -> Bool { return self.inner.usable() }
}
object Bare impl Outer {
    var n: Int
    init() { self.n = 0 }
    func stop() {}
    readonly func usable() -> Bool { return true }
}
""", """var os: [Outer] = [Wrap()]
    match os[0] {
        Wrap(w) -> {
            match w.inner {
                Tcp(t) -> { os[0].stop()  println("{t.usable()} {os[0].usable()}") }
                else -> {}
            }
        }
        else -> {}
    }""", None),
    # The elements of the list moved: another number is the same element.
    "inserted_before": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> {
            xs.insert(0, Tcp())
            xs[1].close()
            println("{t.usable()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    "reversed": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> {
            xs.reverse()
            xs[1].close()
            println("{t.usable()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    "removed_before": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[1] {
        Tcp(t) -> {
            xs.remove(0)
            xs[0].close()
            println("{t.usable()} {xs[0].usable()}")
        }
        else -> {}
    }""", None),
    "inserted_and_assigned": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> {
            val k = 1
            xs.insert(0, Tcp())
            xs[0] = Tcp()
            xs[k].close()
            println("{t.usable()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    # The value has another name.
    "removed_and_changed": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> {
            var o: Link = xs.remove(0)
            o.close()
            println("{t.usable()} {o.usable()}")
        }
        else -> {}
    }""", None),
    "list_taken": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> {
            var ys = xs.take()
            ys[0].close()
            println("{t.usable()} {ys[0].usable()}")
        }
        else -> {}
    }""", None),
    # A pointer to the binding is kept in a value.
    "pointer_in_object": ("stale", "object Kept { val p: *Tcp }\n", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[1] {
        Tcp(t) -> {
            val k = Kept(t)
            xs[1].close()
            println("{k.p.usable()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    "pointer_in_list": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[1] {
        Tcp(t) -> {
            val ps: [*Tcp] = [t]
            xs[1].close()
            println("{ps[0].usable()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    "pointer_in_function_value": ("stale", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[1] {
        Tcp(t) -> {
            val p: *Tcp = t
            val f = func() -> Bool { return p.usable() }
            xs[1].close()
            println("{f()} {xs[1].usable()}")
        }
        else -> {}
    }""", None),
    "another_handle": ("may", "", """val h = shared Holder()
    val k = h
    match h.l {
        Tcp(t) -> { k.l.close()  println("{t.usable()} {h.l.usable()}") }
        else -> {}
    }""", None),
    "copyable_of_numbers": ("ok", "", """var xs: [Link] = [Flag()]
    match xs[0] {
        Flag(f) -> { xs[0].close()  println("{f.usable()} {xs[0].usable()}") }
        else -> {}
    }""", "true false"),
    "all_copyable": ("ok", """interface Lamp {
    readonly func lit() -> Bool
    func off()
}
object Red impl Lamp {
    var on: Bool
    var ns: [Int]
    init() { self.on = true  self.ns = [1] }
    readonly func lit() -> Bool { return self.on and self.ns[0] == 1 }
    func off() { self.on = false  self.ns[0] = 0 }
}
""", """var ls: [Lamp] = [Red()]
    match ls[0] {
        Red(r) -> { ls[0].off()  println("{r.lit()} {ls[0].lit()}") }
    }""", "true false"),
    "another_element": ("ok", "", """var xs: [Link] = [Tcp(), Tcp()]
    match xs[0] {
        Tcp(t) -> { xs[1].close()  shut(xs[1])  println("{t.usable()} {xs[1].usable()}") }
        else -> {}
    }""", "true false"),
    "another_field": ("ok", "", """var h = Holder()
    match h.l {
        Tcp(t) -> { h.bump()  h.n += 1  println("{t.usable()} {h.n}") }
        else -> {}
    }""", "true 2"),
    "holder_replaced": ("ok", "", """var hs: [Holder] = [Holder()]
    match hs[0].l {
        Tcp(t) -> { hs[0] = Holder()  println("{t.usable()} {hs[0].l.usable()}") }
        else -> {}
    }""", "true true"),
    "list_replaced_then_changed": ("ok", "", """var xs: [Link] = [Tcp()]
    match xs[0] {
        Tcp(t) -> { xs = [Tcp()]  xs[0].close()  println("{t.usable()} {xs[0].usable()}") }
        else -> {}
    }""", "true false"),
    "part_of_an_arm_replaced": ("ok", """interface Outer {
    func reset()
}
object Wrap impl Outer {
    var inner: Link
    init() { self.inner = Tcp() }
    func reset() { self.inner = Tcp() }
}
object Bare impl Outer {
    var n: Int
    init() { self.n = 0 }
    func reset() {}
}
""", """var os: [Outer] = [Wrap()]
    match os[0] {
        Wrap(w) -> {
            match w.inner {
                Tcp(t) -> { os[0].reset()  println("{t.usable()}") }
                else -> {}
            }
        }
        else -> {}
    }""", "true"),
    "each_round": ("ok", "", """var xs: [Link] = [Tcp(), Tcp()]
    for i in range(2) {
        match xs[i] {
            Tcp(t) -> { println("{t.usable()}")  xs[i].close() }
            else -> {}
        }
    }""", "true\ntrue"),
    "temporary": ("ok", "func make() -> Link { return Tcp() }\n", """var xs: [Link] = [Tcp()]
    match make() {
        Tcp(t) -> { xs[0].close()  println("{t.usable()}") }
        else -> {}
    }""", "true"),
}

LIST_LETS_GO = ("removed_and_changed", "list_taken", "list_replaced_then_changed")
# The field it replaces is a Link, and a Rows owns a list the match around it
# would hold: possible, so `strict` alone reports it (#2411).
PERHAPS_HELD = ("part_of_an_arm_replaced",)


def cell_program(place, change):
    decls, before, name = PLACES[place]
    arm = CHANGES[change][1].replace("P.", name + ".").replace("P)", name + ")")
    arm = arm.replace("P =", name + " =").replace("P is", name + " is")
    lines = "\n".join("            " + line for line in arm.split("\n"))
    return (f"{PRELUDE}{decls}func main() {{\n    {before}\n    match {name} {{\n"
            f"        Tcp(t) -> {{\n{lines}\n        }}\n        else -> {{}}\n    }}\n}}\n")


def run(cmd, timeout=120):
    done = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return done.returncode, done.stdout + done.stderr


def check(ironc, work, name, verdict, text, want):
    source = os.path.join(work, name + ".iron")
    with open(source, "w") as f:
        f.write(text)
    problems = []
    for mode in ("off", "on", "strict"):
        code, out = run([ironc, "check", "--borrow-check=" + mode, source])
        refuse = verdict == "stale" or (verdict == "may" and mode != "off")
        if refuse and (code == 0 or "E0377" not in out or "as it was matched" not in out):
            problems.append(f"{mode}: not refused\n{out}")
        # The list lets go of the matched element as well: an error of its
        # own where the checker is on (#2411).
        held = name in LIST_LETS_GO and mode != "off"
        if refuse and out.count("error[") != 1 + held:
            problems.append(f"{mode}: not the errors expected\n{out}")
        if held and "while an arm of a `match` on" not in out:
            problems.append(f"{mode}: the change of the list is not refused\n{out}")
        perhaps = name in PERHAPS_HELD and mode == "strict"
        if perhaps and (out.count("error[") != 1 or "E0381" not in out):
            problems.append(f"{mode}: not the one E0381\n{out}")
        if not refuse and not held and not perhaps and code != 0:
            problems.append(f"{mode}: refused\n{out}")
    binary = os.path.join(work, name + ".bin")
    waive = [] if verdict == "ok" and name not in LIST_LETS_GO else ["--no-borrow-check"]
    code, out = run([ironc, "build", *waive, source, "-o", binary])
    if code != 0:
        problems.append("does not build\n" + out)
    else:
        code, out = run([binary])
        want = want if verdict == "ok" else "true false"
        if code != 0 or out.strip() != want:
            problems.append(f"prints {out.strip()!r} (exit {code}), expected {want!r}")
        for path in (binary, binary + ".exe"):   # (the program is a .exe on Windows)
            if os.path.exists(path):
                os.unlink(path)
    return name, problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("work")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    os.makedirs(args.work, exist_ok=True)
    jobs = []
    for place in PLACES:
        for change, cell in CHANGES.items():
            jobs.append((f"{place}__{change}", cell[0], cell_program(place, change),
                         cell[2] if len(cell) > 2 else None))
    for name, (verdict, decls, body, want) in SINGLE.items():
        jobs.append((name, verdict, f"{PRELUDE}{decls}func main() {{\n    {body}\n}}\n", want))
    jobs = [j for j in jobs if args.only in j[0]]
    failed = 0
    counts = {}
    with ThreadPoolExecutor(args.j) as pool:
        for name, problems in pool.map(lambda j: check(args.ironc, args.work, *j), jobs):
            for p in problems:
                print(f"FAIL {name}: {p}")
            failed += bool(problems)
    for j in jobs:
        counts[j[1]] = counts.get(j[1], 0) + 1
    if failed or not jobs:
        print(f"type_match_place_changed: {failed} of {len(jobs)} programs failed")
        return 1
    print(f"type_match_place_changed OK ({len(jobs)} programs: "
          + ", ".join(f"{v} {k}" for k, v in sorted(counts.items())) + ")")
    return 0


if __name__ == "__main__":
    sys.exit(main())
