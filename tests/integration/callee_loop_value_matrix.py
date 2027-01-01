#!/usr/bin/env python3
"""A function value against the `for` loop it is run in, by the way the loop gets it (#2582).

A loop over a global list runs a function that changes the list. No name at the
loop, nor at the call that gives the function, says which function it is: it
comes out of a `var`, a global `val`, a field, an element, a call, or it is
handed to another function value. Every case is a few functions with a list of
their own, a batch of them is compiled once with the checker off, and each is
run: one that stops at the pin of the loop must be E0377 with `on` and with
`strict`, and one that runs to its end must be accepted. A loop over a view
is not run: many are an error of every build (#2551). It must be E0377 where
the same loop over the list stops.

KNOWN names what is accepted and left to the pin.

    callee_loop_value_matrix.py IRONC [--jobs N] [--only TEXT] [--list]
"""
import argparse, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """import os
func text(n: Int) -> String { return "a text that is too long to be kept in place {n}" }
object Shelf {
    var xs: [String]
    init() { self.xs = [text(1), text(2)] }
}
object Keep {
    var f: func() -> Void
    init(f: func() -> Void) { self.f = f }
}
func nop() {}
func now(f: func() -> Void) { f() }
func never(f: func() -> Void) { println("not run") }
func wrap(f: func() -> Void) -> func() -> Void { return func() { f() } }
func same(f: func() -> Void) -> func() -> Void { return f }
"""
# `$` ends every name of a case with its number.
# What the loop is over: (globals, the list, the head of the loop).
LISTS = {
    "list": ("var g$: [String] = [text(1), text(2)]\n", "g$", "g$"),
    "view": ("var g$: [String] = [text(1), text(2)]\n", "g$", "g$.view()"),
    "field": ("var b$: Shelf = Shelf()\n", "b$.xs", "b$.xs"),
    "row": ("var r$: [[String]] = [[text(1), text(2)], [text(3)]]\n", "r$[0]", "r$[0]"),
}
# What the function does to the list `@`.
CHANGES = {
    "pop": "@.pop()", "push": "for i in range(40) { @.push(text(i)) }", "assign": "@ = [text(7)]",
    "element": "@[0] = text(8)", "read": 'println("{@.len()}")', "other": "z$.push(text(9))",
}
STOPS = ("pop", "push", "assign")
# (The element is read before the function runs: read after it, a function
# value that no name shows is refused by the rule of the loop variable,
# whatever it does.)
LOOP = "for s in %s {\n        println(s)\n        %s\n    }"
# The loop `walk$` gives the case, and the function `F`: (text with F, walks).
EACH = "func walk$(f: func() -> Void) {\n    LOOP(f())\n}\n"
AP = "func(k: func() -> Void) { k() }"
ROUTES = {
    # The function goes to a callee that loops.
    "var": EACH + "func case_$() {\n    var k = F\n    walk$(k)\n}\n",
    "var set later": EACH + "func case_$() {\n    var k = nop\n    k = F\n    walk$(k)\n}\n",
    "var wrapper": EACH + "func in$(f: func() -> Void) {\n    var k = func() { f() }\n    walk$(k)\n}\nfunc case_$() { in$(F) }\n",
    "wrapped by a call": EACH + "func in$(f: func() -> Void) {\n    val k = wrap(f)\n    walk$(k)\n}\nfunc case_$() { in$(F) }\n",
    "handed through a call": EACH + "func case_$() { walk$(same(F)) }\n",
    "made by a call": EACH + "func make$() -> func() -> Void { return F }\nfunc case_$() { walk$(make$()) }\n",
    "made by two calls": EACH + "func one$() -> func() -> Void { return F }\nfunc make$() -> func() -> Void { return one$() }\nfunc case_$() { walk$(make$()) }\n",
    "one of two": EACH + "func make$(b: Bool) -> func() -> Void {\n    if b { return nop }\n    return F\n}\nfunc case_$() { walk$(make$(false)) }\n",
    "global val": EACH + "val k$: func() -> Void = F\nfunc case_$() { walk$(k$) }\n",
    "global val of a global val": EACH + "val a$: func() -> Void = F\nval k$: func() -> Void = a$\nfunc case_$() { walk$(k$) }\n",
    "global list of functions": EACH + "val k$: [func() -> Void] = [nop, F]\nfunc case_$() { walk$(k$[1]) }\n",
    "element": EACH + "func case_$() {\n    val l = [F]\n    walk$(l[0])\n}\n",
    "field": EACH + "func case_$() {\n    val h = Keep(F)\n    walk$(h.f)\n}\n",
    # The loop calls it, or hands it to what runs it.
    "called, global val": "val k$: func() -> Void = F\nfunc case_$() {\n    LOOP(k$())\n}\n",
    "called, element of a global": "val k$: [func() -> Void] = [F]\nfunc case_$() {\n    LOOP(k$[0]())\n}\n",
    "called, var": "func case_$() {\n    var k = F\n    LOOP(k())\n}\n",
    "called, made by a call": "func make$() -> func() -> Void { return F }\nfunc case_$() {\n    LOOP(make$()())\n}\n",
    "called, kept in a list": "func walk$(f: func() -> Void) {\n    val l = [f]\n    LOOP(l[0]())\n}\nfunc case_$() { walk$(F) }\n",
    "called, kept in a field": "func walk$(f: func() -> Void) {\n    val k = Keep(f)\n    LOOP(k.f())\n}\nfunc case_$() { walk$(F) }\n",
    "called, field of an element": "func walk$(f: func() -> Void) {\n    val k = [Keep(f)]\n    LOOP(now(func() { k[0].f() }))\n}\nfunc case_$() { walk$(F) }\n",
    "called in the lambda of a global": "val a$: func() -> Void = F\nval k$: func() -> Void = func() { a$() }\nfunc case_$() {\n    LOOP(k$())\n}\n",
    "handed to a value": "func walk$(f: func() -> Void, ap: func(func() -> Void) -> Void) {\n    LOOP(ap(f))\n}\nfunc case_$() { walk$(F, now) }\n",
    "handed to a lambda": "func walk$(f: func() -> Void, ap: func(func() -> Void) -> Void) {\n    LOOP(ap(f))\n}\nfunc case_$() { walk$(F, " + AP + ") }\n",
    "handed on to a lambda": "func walk$(f: func() -> Void, ap: func(func() -> Void) -> Void) {\n    LOOP(ap(f))\n}\nfunc in$(f: func() -> Void) { walk$(f, " + AP + ") }\nfunc case_$() { in$(F) }\n",
    "handed to one that drops it": "func walk$(f: func() -> Void, ap: func(func() -> Void) -> Void) {\n    LOOP(ap(f))\n}\nfunc case_$() { walk$(F, never) }\n",
    "handed in the loop": "func walk$(ap: func(func() -> Void) -> Void) {\n    LOOP(ap(F))\n}\nfunc case_$() { walk$(now) }\n",
    # The function that loops is the value.
    "the loop is the value": EACH + "func ap$(w: func(func() -> Void) -> Void, f: func() -> Void) { w(f) }\nfunc case_$() { ap$(walk$, F) }\n",
    "the loop is a lambda": "func ap$(w: func(func() -> Void) -> Void, f: func() -> Void) { w(f) }\nfunc case_$() {\n    ap$(func(q: func() -> Void) {\n    LOOP(q())\n    }, F)\n}\n",
    "the loop is a global val": EACH + "val w$: func(func() -> Void) -> Void = walk$\nfunc case_$() { w$(F) }\n",
    "the loop is given on": EACH + "func ap$(w: func(func() -> Void) -> Void, f: func() -> Void) { w(f) }\nfunc in$(w: func(func() -> Void) -> Void) { ap$(w, F) }\nfunc case_$() { in$(walk$) }\n",
    "the loop is given the function inside": EACH + "func ap$(w: func(func() -> Void) -> Void) { w(F) }\nfunc case_$() { ap$(walk$) }\n",
    # Right for every function: it does not run under the loop.
    "never turns": "func walk$(f: func() -> Void) {\n    val k = [f]\n    for i in range(0) { k[0]() }\n    LOOP(nop())\n}\nfunc case_$() { walk$(F) }\n",
    "never turns, in the loop": "func walk$(f: func() -> Void) {\n    var k = f\n    LOOP(for i in range(0) { k() })\n}\nfunc case_$() { walk$(F) }\n",
    "a condition that is false": "func walk$(f: func() -> Void) {\n    LOOP(if false { wrap(f)() })\n}\nfunc case_$() { walk$(F) }\n",
    "after the loop, out of a field": "func walk$(f: func() -> Void) {\n    val k = Keep(f)\n    LOOP(nop())\n    k.f()\n}\nfunc case_$() { walk$(F) }\n",
    "after the loop": "func walk$(f: func() -> Void) {\n    val k = [f]\n    LOOP(nop())\n    k[0]()\n}\nfunc case_$() { walk$(F) }\n",
    "another function of the list": EACH + "func case_$() {\n    val l = [nop, F]\n    walk$(l[0])\n    l[1]()\n}\n",
    # A global `var` may be given another function by any code.
    "global var": EACH + "var k$: func() -> Void = F\nfunc case_$() { walk$(k$) }\n",
}
# A lambda written in the function in the middle, given to a function value
# that its caller chose.
MIDDLE = {"handed in the loop", "the loop is given on", "the loop is given the function inside"}


# Refused by another rule, and the run is clean: an element that is replaced by
# a function the loop is given by name or as a lambda (manual 6.9.7), and a
# function that changes a global given to one that is read out of a global,
# which may hold a view of it (#2570).
BY_NAME = {"handed to a lambda", "the loop is a lambda"}


def known(route, how):
    return route == "global var" or (route in MIDDLE and how == "lambda")


def programs():
    for over, (glob, place, head) in LISTS.items():
        for change, does in CHANGES.items():
            body = does.replace("@", place)
            for how in ("named", "lambda"):
                # (A lambda that changes a global list itself is E0328 once it is kept.)
                fn = "does$" if how == "named" else "func() { does$() }"
                for route, text in ROUTES.items():
                    text = re.sub(r"LOOP\((.*)\)\n", lambda m: LOOP % (head, m.group(1)) + "\n", text)
                    own = glob + "var z$: [String] = []\nfunc does$() { %s }\n" % body
                    yield (over, change, how, route), own + re.sub(r"\bF\b", lambda m: fn, text)


PIN = "in use"
BATCH = 80


def errors_of(out):
    return [(int(m.group(3)), m.group(1), m.group(2), m.group(0)) for m in
            re.finditer(r"error\[(E\d+)\]: (.*)\n\s*--> .*?:(\d+):\d+(?:\n(?!error\[).*)*", out)]


def batch(ironc, tmp, env, at, cases):
    text, first = HEAD, []
    for i, (_, body) in enumerate(cases):
        first.append(text.count("\n") + 1)
        text += body.replace("$", str(i))
    last = text.count("\n")
    text += "func main() {\n    val which = OS.env_or(\"CASE\", \"\")\n"
    text += "".join('    if which == "%d" { case_%d() }\n' % (i, i) for i in range(len(cases))) + "}\n"
    src = os.path.join(tmp, "b%d.iron" % at)
    with open(src, "w") as f:
        f.write(text)
    told = {}
    for mode in ("on", "strict"):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, src], capture_output=True, text=True, env=env)
        got = {}
        for line, code, message, _ in errors_of(r.stderr + r.stdout):
            if code != "E0377" or line < first[0] or line > last:
                return [(("batch", str(at)), "BROKEN", "%s:%d %s %s" % (src, line, code, message))]
            got.setdefault(max(k for k in range(len(first)) if first[k] <= line), []).append(message)
        if (r.returncode != 0) != bool(got):
            return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:300])]
        told[mode] = got
    if cases[0][0][0] == "view":
        return [(name, "view", bool(told["on"].get(i)) and bool(told["strict"].get(i)))
                for i, (name, _) in enumerate(cases)]
    out = src[:-5]
    r = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", out], capture_output=True, text=True, env=env)
    if r.returncode:
        return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:300])]
    results = []
    for i, (name, _) in enumerate(cases):
        on, strict = told["on"].get(i, []), told["strict"].get(i, [])
        r = subprocess.run([out], capture_output=True, text=True, env=dict(env, CASE=str(i)))
        stops = r.returncode != 0
        _, change, how, route = name
        if stops and PIN not in r.stderr or not stops and not r.stdout:
            results.append((name, "BROKEN", r.stderr[:300] or "the case did not run"))
        elif bool(on) != bool(strict):
            results.append((name, "MODES", "%s %s" % (on, strict)))
        elif len(on) > 1:
            results.append((name, "TWICE", "; ".join(on)))
        elif bool(on) == stops:
            results.append((name, "ok", stops))
        elif stops and known(route, how):
            results.append((name, "known", stops))
        elif not stops and change == "element" and route in BY_NAME or \
                change in ("element", "other") and route == "the loop is a global val":
            results.append((name, "other rule", ""))
        else:
            results.append((name, "ACCEPTED" if stops else "REFUSED", "; ".join(on)))
    return results


def main():
    p = argparse.ArgumentParser()
    p.add_argument("ironc")
    p.add_argument("--jobs", type=int, default=2)
    p.add_argument("--list", action="store_true")
    p.add_argument("--only", default="")
    a = p.parse_args()
    ironc = os.path.abspath(a.ironc)
    todo = [x for x in programs() if a.only in " / ".join(x[0])]
    if a.list:
        for name, text in todo:
            print("== " + " / ".join(name))
            if a.only:
                print(text)
        return 0
    env = dict(os.environ, IRON_OFFLINE="1")
    batches = []
    for over in LISTS:
        mine = [x for x in todo if x[0][0] == over]
        batches += [mine[i:i + BATCH] for i in range(0, len(mine), BATCH)]
    with tempfile.TemporaryDirectory() as tmp:
        with ThreadPoolExecutor(a.jobs) as pool:
            got = [g for part in pool.map(lambda b: batch(ironc, tmp, env, *b), enumerate(batches)) for g in part]
    stops = {g[0][1:] for g in got if g[0][0] == "list" and g[2] is True}
    for i, (name, what, told) in enumerate(got):
        if what == "view":
            missed = name[1:] in stops and not told and not known(name[3], name[2])
            got[i] = (name, "ACCEPTED" if missed else "ok", "")
    bad = [g for g in got if g[1] not in ("ok", "known", "other rule")]
    for name, what, why in bad[:60]:
        print(what, " / ".join(name), why)
    print("%d programs, %d left to the pin (known), %d refused by another rule, %d wrong" %
          (len(got), sum(g[1] == "known" for g in got), sum(g[1] == "other rule" for g in got), len(bad)))
    if bad or not got:
        return 1
    print("callee_loop_value_matrix OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
