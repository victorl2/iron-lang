#!/usr/bin/env python3
"""A place is compared the same however deep it lies (#1738).

borrow_deep_places_matrix.py IRONC [--jobs N] [--only TEXT] [--keep DIR]

B3 names a list, a String or an element by a binding and a path of steps. A
path has a limit (PLACE_MAX in src/analyzer/borrow_structural.c), and a place
past it had no hold and no effect: a change of it under a loop or a view was
accepted in every mode. This writes each program at several depths. The one
with a short path is the oracle: every deeper one must get its verdict, in a
default build and with the checker on.

A program is a hold (a loop, a view of a list, of a String, of an array in an
element of a list, ...) and a route by which the place is changed (by name,
by a function given a part of it, by one that calls itself, through a view
parameter, by a lambda, ...). Its near miss changes another place beside it:
that one is accepted at a short path, and must be at each depth a source can
write in full (WRITTEN steps). Past that the path is cut, and a near miss may
be refused.
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

# `n` objects around the leaf: a path of n + 1 steps to its fields.
SHORT = 2
DEPTHS = [7, 8, 9, 14, 15, 24]
# The longest path that is kept as it is written (PLACE_WRITTEN).
WRITTEN = 15
# A view of a local, and one given as a writable view, is refused by E0370
# where that rule looks at it first.
REFUSED = ("E0377", "E0370")
# The steps E0370 tells two places apart by (IRON_FLOW_PLACE_MAX).
FLOW_STEPS = 8

LEAF = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
enum Bag {
    Items([Int]),
    Empty
}
interface Change {
    func go() -> Void
}
object Row {
    var label: String
    var cells: [String; 2]
    init(i: Int) {
        self.label = name(i)
        self.cells = [name(i), name(i + 1)]
    }
}
object Pair {
    var best: [String; 2]
    init() { self.best = [name(1), name(2)] }
}
object N0 {
    var last: Pair?
    var past: Pair?
    var xs: [Int]
    var ys: [Int]
    var rows: [Row]
    var more: [Row]
    var text: String
    var other: String
    var bag: Bag
    var sack: Bag
    var pair: [String; 2]
    var twin: [String; 2]
    var lines: shared [String]
    init() {
        self.last = Pair()
        self.past = Pair()
        self.xs = [1, 2, 3]
        self.ys = [1, 2, 3]
        self.rows = [Row(1), Row(2)]
        self.more = [Row(1), Row(2)]
        self.text = name(5)
        self.other = name(6)
        self.bag = Bag.Items([1, 2, 3])
        self.sack = Bag.Items([1, 2, 3])
        self.pair = [name(1), name(2)]
        self.twin = [name(1), name(2)]
        self.lines = shared [name(1), name(2)]
    }
    func wipe() { self.xs.clear() }
    func wipe_ys() { self.ys.clear() }
    func grow() { for i in range(99) { self.rows.push(Row(i)) } }
    func grow_more() { for i in range(99) { self.more.push(Row(i)) } }
    func retext() { self.text = name(8) }
    func reother() { self.other = name(8) }
    func relabel() { self.rows[0].label = name(9) }
    func relabel_more() { self.more[0].label = name(9) }
    func rebag() { self.bag = Bag.Empty }
    func resack() { self.sack = Bag.Empty }
    func repair() { self.pair = [name(8), name(9)] }
    func retwin() { self.twin = [name(8), name(9)] }
    func unlast() { self.last = null }
    func unpast() { self.past = null }
    func reline() { self.lines[0] = name(9) }
}
"""

# hold: (text before the change, text after it, what the change must reach)
HOLDS = {
    "for_xs": ("    for x in {p}.xs {{\n", '        println("{{x}}")\n    }}\n', "xs"),
    "for_rows": ("    for r in {p}.rows {{\n", '        println("{{r.label}}")\n    }}\n', "label"),
    "view_rows": ("    val v = {p}.rows.view()\n", "    println(v[0].label)\n", "rows"),
    "view_text": ("    val v = {p}.text.bytes()\n", '    println("{{v[0]}}")\n', "text"),
    "view_label": ("    val v = {p}.rows[0].label.bytes()\n", '    println("{{v[0]}}")\n', "label"),
    "view_label_rows": ("    val v = {p}.rows[0].label.bytes()\n", '    println("{{v[0]}}")\n', "rows"),
    # The operand rule (borrow_operands.c), which names places by itself.
    "match_bag": ("    match {p}.bag {{\n        Bag.Items(xs) -> {{\n",
                  '            println("{{xs[0]}}")\n        }}\n        Bag.Empty -> println("none")\n    }}\n',
                  "bag"),
    "for_pair": ("    for s in {p}.pair {{\n", "        println(s.upper())\n    }}\n", "pair"),
    "for_lines": ("    for s in {p}.lines {{\n", "        println(s.upper())\n    }}\n", "lines"),
    # An array in an optional value, which ends with it (Place.within, #3021).
    # A null check says nothing of a long path (E0204): a function that is given
    # the leaf reads it, and the steps are put together at the call.
    "view_last": ("    if {p}.last != null {{\n    val v = {p}.last.best.view()\n",
                  "    println(v[0])\n    }}\n", "last"),
    "view_cells": ("    val v = {p}.rows[0].cells.view()\n", "    println(v[0])\n", "rows"),
}
# target -> (change by name, near miss, method, method of the near miss)
CHANGES = {
    "xs": ("{q}.xs.clear()", "{q}.ys.clear()", "wipe", "wipe_ys"),
    "rows": ("for i in range(99) {{ {q}.rows.push(Row(i)) }}",
             "for i in range(99) {{ {q}.more.push(Row(i)) }}", "grow", "grow_more"),
    "bag": ("{q}.bag = Bag.Empty", "{q}.sack = Bag.Empty", "rebag", "resack"),
    "pair": ("{q}.pair = [name(8), name(9)]", "{q}.twin = [name(8), name(9)]", "repair", "retwin"),
    "last": ("{q}.last = null", "{q}.past = null", "unlast", "unpast"),
    # (Two handles may be to one list: no near miss.)
    "lines": ("{q}.lines[0] = name(9)", None, "reline", None),
    "text": ("{q}.text = name(8)", "{q}.other = name(8)", "retext", "reother"),
    "label": ("{q}.rows[0].label = name(9)", "{q}.more[0].label = name(9)", "relabel",
              "relabel_more"),
}


def chain(n, elements):
    """N1..Nn, each around the one before it: in a field, or in a list."""
    out = []
    for i in range(1, n + 1):
        if elements and i % 2:
            out.append(f"object N{i} {{\n    var c: [N{i-1}]\n    init() {{ self.c = [N{i-1}()] }}\n}}\n")
        else:
            out.append(f"object N{i} {{\n    var c: N{i-1}\n    init() {{ self.c = N{i-1}() }}\n}}\n")
    return "".join(out)


def path(root, top, low, elements):
    """From an Ntop to the Nlow in it."""
    out = root
    for i in range(top, low, -1):
        out += ".c[0]" if elements and i % 2 else ".c"
    return out


def program(hold, route, n, elements, near):
    """The text, or None when the route has no form for the hold."""
    before, after, target = HOLDS[hold]
    by_name, miss, method, method_miss = CHANGES[target]
    if near and not miss:
        return None
    change = miss if near else by_name
    call = method_miss if near else method
    glob = route.startswith("global")
    root = "g" if glob else "a"
    leaf = path(root, n, 0, elements)
    funcs = ""
    body = ""
    if route == "name":
        body = change.format(q=leaf)
    elif route == "method":
        body = f"{leaf}.{call}()"
    elif route == "var_whole":
        funcs = f"func touch(var t: N{n}) {{ {change.format(q=path('t', n, 0, elements))} }}\n"
        body = "touch(a)"
    elif route == "var_part":
        mid = n // 2
        funcs = f"func touch(var t: N{mid}) {{ {change.format(q=path('t', mid, 0, elements))} }}\n"
        body = f"touch({path('a', n, mid, elements)})"
    elif route == "var_steps":
        # One function for each object on the way: the path grows call by call.
        funcs = f"func touch0(var t: N0) {{ {change.format(q='t')} }}\n"
        for i in range(1, n + 1):
            funcs += f"func touch{i}(var t: N{i}) {{ touch{i-1}({path('t', i, i - 1, elements)}) }}\n"
        body = f"touch{n}(a)"
    elif route == "var_relay":
        funcs = (f"func touch(var t: N{n}) {{ {change.format(q=path('t', n, 0, elements))} }}\n"
                 f"func relay(var t: N{n}) {{ touch(t) }}\n")
        body = "relay(a)"
    elif route == "global":
        funcs = f"func touch() {{ {change.format(q=leaf)} }}\n"
        body = "touch()"
    elif route == "global_method":
        funcs = f"func touch() {{ {leaf}.{call}() }}\n"
        body = "touch()"
    elif route == "interface":
        # (A `match` is held against all that a method called through an
        # interface changes, taken together: no near miss.)
        # (A list of numbers changed by such a method is left to the check at
        # run time, under a loop.)
        if hold == "for_xs" or (near and hold == "match_bag"):
            return None
        funcs = (f"object Do impl Change {{\n    var k: Int\n    init() {{ self.k = 1 }}\n"
                 f"    func go() -> Void {{ {change.format(q=path('g', n, 0, elements))} }}\n}}\n"
                 "var c: Change = Do()\n")
        leaf = path("g", n, 0, elements)
        glob = True
        body = "c.go()"
    elif route == "lambda":
        funcs = "func run(f: func() -> Void) { f() }\n"
        body = f"run(func() {{ {change.format(q=leaf)} }})"
        leaf = path("g", n, 0, elements)
        body = body.replace("a.c", "g.c")
        root = "g"
        glob = True
    elif route == "view_param":
        if target != "label":
            return None
        rows = "more" if near else "rows"
        funcs = "func touch(m: ViewMut[Row]) { m[0].label = name(9) }\n"
        body = f"touch({leaf}.{rows}.view_mut())"
    elif route in ("view_result", "view_result_callee"):
        # A write through a view that a function made of something under what
        # it was given (#2906). Where that lies is not known: no near miss.
        # (Such a function has one parameter that is a list: `c` of an object
        # with an odd number.)
        if target != "label" or near or not elements:
            return None
        glob = True
        leaf = path("g", n, 0, elements)
        mid = n // 4 * 2
        funcs = (f"func pick(var ts: [N{mid}]) -> ViewMut[Row] {{\n"
                 f"    return {path('ts[0]', mid, 0, elements)}.rows.view_mut()\n}}\n")
        write = f"pick({path('g', n, mid + 1, elements)}.c)[0].label = name(9)"
        if route == "view_result":
            body = write
        else:
            funcs += f"func touch() {{ {write} }}\n"
            body = "touch()"
    elif route == "global_clash":
        # The hold is in a function that is given the place.
        if hold not in ("view_label",):
            return None
        rows = "more" if near else "rows"
        funcs = (f"func uses(m: ViewMut[Row]) {{\n    val b = {leaf}.rows[0].label.bytes()\n"
                 f"    m[0].label = name(77)\n    println(\"{{b[0]}}\")\n}}\n")
        return (LEAF + chain(n, elements) + f"var g: N{n} = N{n}()\n" + funcs +
                f"//iron:borrow\nfunc main() {{\n    uses({leaf}.{rows}.view_mut())\n}}\n")
    elif route == "global_loop_runs":
        # A callee iterates the list while it runs the function it is given.
        if hold not in ("for_xs", "for_rows"):
            return None
        funcs = (f"func each(f: func() -> Void) {{\n" + before.format(p=leaf) +
                 "        f()\n" + after.format() + "}\n" +
                 f"func touch() {{ {change.format(q=leaf)} }}\n")
        return (LEAF + chain(n, elements) + f"var g: N{n} = N{n}()\n" + funcs +
                "//iron:borrow\nfunc main() {\n    each(touch)\n}\n")
    if not body:
        return None
    if hold == "view_last":
        if route not in ("global", "global_method", "interface"):
            return None
        return (LEAF + chain(n, elements) + f"var g: N{n} = N{n}()\n" + funcs +
                "func shows(var t: N0) {\n" + before.format(p="t") + "    " + body + "\n" +
                after.format() + "}\n" + f"//iron:borrow\nfunc main() {{\n    shows({leaf})\n}}\n")
    decl = f"var g: N{n} = N{n}()\n" if glob else ""
    local = "" if glob else f"    var a = N{n}()\n"
    # (What an arm reads is held in every build: the marker would check it.)
    marker = "" if hold == "match_bag" else "//iron:borrow\n"
    return (LEAF + chain(n, elements) + decl + funcs + marker + "func main() {\n" + local +
            before.format(p=leaf) + "    " + body + "\n" + after.format() + "}\n")


def steps(hold, n, elements):
    """The longest path the program names."""
    if hold == "view_last":
        return (n + (n + 1) // 2 if elements else n) + 2
    return (n + (n + 1) // 2 if elements else n) + (3 if HOLDS[hold][2] == "label" or
                                                    hold in ("view_label_rows", "view_cells") else 1)


ROUTES = ["name", "method", "var_whole", "var_part", "var_steps", "var_relay", "global",
          "global_method", "interface", "lambda", "view_param", "view_result",
          "view_result_callee", "global_clash", "global_loop_runs"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--keep", default="")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    tmp = None
    if args.keep:
        work = os.path.abspath(args.keep)
        os.makedirs(work, exist_ok=True)
    else:
        tmp = tempfile.TemporaryDirectory()
        work = tmp.name

    def verdict(name, mode):
        file = os.path.join(work, name + ".iron")
        flags = ["--borrow-check=on"] if mode == "on" else []
        r = subprocess.run([ironc, "check", *flags, file], capture_output=True, text=True, timeout=300,
                           cwd=work, check=False)
        out = r.stdout + r.stderr
        codes = sorted({w[6:11] for w in out.split("\n") if w.startswith("error[E")})
        if r.returncode not in (0, 1) or (r.returncode == 1 and not codes):
            return "BROKEN " + out[:300]
        return "ok" if r.returncode == 0 else ",".join(codes)

    cells = []
    for hold in HOLDS:
        for route in ROUTES:
            for elements in (False, True):
                for near in (False, True):
                    for n in [SHORT] + DEPTHS:
                        text = program(hold, route, n, elements, near)
                        if text is None:
                            continue
                        name = "_".join([hold, route, "list" if elements else "field",
                                         "near" if near else "hit", str(n)])
                        if args.only and args.only not in name:
                            continue
                        with open(os.path.join(work, name + ".iron"), "w", encoding="utf-8") as f:
                            f.write(text)
                        cells.append(((hold, route, elements, near), n, name))
    results = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        jobs = {pool.submit(verdict, name, mode): (key, n, mode, name)
                for key, n, name in cells for mode in ("default", "on")}
        for job in concurrent.futures.as_completed(jobs):
            key, n, mode, name = jobs[job]
            results[(key, n, mode)] = (job.result(), name)
    bad = []
    cut = {"default": [], "on": []}
    rejected = {"default": 0, "on": 0}
    for (key, n, mode), (got, name) in sorted(results.items(), key=lambda kv: kv[1][1]):
        near = key[3]
        want, _ = results.get((key, SHORT, mode), (None, None))
        if got.startswith("BROKEN"):
            bad.append(f"{name} ({mode}): {got}")
        elif near and want != "ok":
            # The rule for a view of a local (E0370) goes by the variable.
            if not key[0].startswith("view"):
                bad.append(f"{name} ({mode}): the near miss with a short path is refused: {got}")
        elif not near and n == SHORT and mode == "on" and got not in REFUSED:
            bad.append(f"{name} ({mode}): the change with a short path is not refused: {got}")
        elif want is not None and got != want and not (got in REFUSED and want in REFUSED):
            limit = FLOW_STEPS if got == "E0370" else WRITTEN
            if near and steps(key[0], n, key[2]) > limit:
                cut[mode].append(name)
            elif near:
                bad.append(f"{name} ({mode}): a near miss with a path of "
                           f"{steps(key[0], n, key[2])} steps is refused: {got}")
            else:
                bad.append(f"{name} ({mode}): {got}, and {want} with a short path")
        elif not near and got != "ok":
            rejected[mode] += 1
    for line in bad:
        print("FAIL " + line)
    for mode, names in cut.items():
        print(f"{mode}: {len(names)} near misses refused past a cut")
    print(f"{len(results)} verdicts, {rejected['default']} refused by default and {rejected['on']} "
          f"with the checker as with a short path, {len(bad)} wrong")
    if not bad:
        print("borrow_deep_places_matrix OK")
    if tmp:
        tmp.cleanup()
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
