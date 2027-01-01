#!/usr/bin/env python3
"""A function given to a callee, against the `for` loop the callee runs it in (#2130).

The callee loops over a list, a row or a map that lies behind a `shared`
handle the caller gives, and runs the function it is given in that
loop. The function changes what the loop is over: under a name it captured, or
under its own parameter, which the callee fills. Each program (a function of a batch
that is compiled once) is built with the checker off and run: one that stops
at the pin of the loop must be E0377 with `on` and with `strict`, and one that
runs to its end must be accepted.

Two columns are not told by the run and are said in the table: an element that
is assigned (the loop variable is the element as it sits, so it is E0377, and
the run is clean because the turn keeps it), and KNOWN, what is accepted and
left to the pin.

    callee_loop_given_matrix.py IRONC [--jobs N] [--only TEXT] [--list]
"""
import argparse, os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = """func text(n: Int) -> String { return "a text that is too long to be kept in place {n}" }
object H {
    var xs: [String]
    var ys: [String]
    var rows: [[Int]]
    var m: Map[Int, String]
    init() { self.xs = [text(1), text(2)]
        self.ys = [text(3)]
        self.rows = [[1, 2], [3]]
        self.m = Map[Int, String]()
        self.m.put(1, text(1))
        self.m.put(2, text(2)) }
    func walk(f: func() -> Void) { @LOOP(self){ f() } }
    func handed(f: func() -> Void) { self.walk(f) }
    func boxed(f: func() -> Void) { self.walk(func() { f() }) }
    func walk_o(f: func(shared H) -> Void, o: shared H) { @LOOP(self){ f(o) } }
}
func walk_f(h: shared H, f: func() -> Void) { @LOOP(h){ f() } }
func over(h: shared H, f: func() -> Void) { h.walk(f) }
func over_f(h: shared H, f: func() -> Void) { walk_f(h, f) }
func wrapped(h: shared H, f: func() -> Void) { walk_f(h, func() { f() }) }
func walk_p(h: shared H, f: func(shared H) -> Void) { @LOOP(h){ f(h) } }
func over_p(h: shared H, f: func(shared H) -> Void) { walk_p(h, f) }
func two(a: shared H, b: shared H, f: func(shared H) -> Void) { @LOOP(a){ f(b) } }
func ap(f: func(shared H) -> Void, h: shared H) { f(h) }
func walk_ap(h: shared H, f: func(shared H) -> Void) { @LOOP(h){ ap(f, h) } }
func after(h: shared H, f: func(shared H) -> Void) { @LOOP(h){ println("a turn") }
    f(h) }
func apart(h: shared H, o: shared H, f: func(shared H) -> Void) { @LOOP(h){ f(o) }
    f(h) }
"""
LOOPS = {
    "list": ("xs", "for x in %s.xs {\n        %s\n        println(x) }"),
    "row": ("rows", "for x in %s.rows[0] {\n        %s\n        println(\"{x}\") }"),
    "map": ("m", "for (k, x) in %s.m {\n        %s\n        println(x) }"),
}
# What the function does to the handle `@`. (name: kinds of loop, text, "elem"
# for an element that is assigned)
CHANGES = {
    "clear": {"list": "@.xs.clear()", "row": "@.rows[0].clear()", "map": "@.m.clear()"},
    "assign": {"list": "@.xs = [text(9)]", "row": "@.rows[0] = [9]", "map": "@.m = Map[Int, String]()"},
    "grow": {"list": "for i in range(60) { @.xs.push(text(i)) }", "row": "for i in range(60) { @.rows[0].push(i) }"},
    "outer clear": {"row": "@.rows.clear()"},
    "outer assign": {"row": "@.rows = [[9]]"},
    "outer push": {"row": "@.rows.push([7])"},
    "by a function": {k: "wipe(@)" for k in LOOPS},
    "element": {"list": "@.xs[0] = text(9)"},
    "other field": {k: "@.ys.clear()" for k in LOOPS},
    "read": {"list": 'println("{@.xs.len()}")', "row": 'println("{@.rows.len()}")', "map": 'println("{@.m.len()}")'},
}
WIPE = "func wipe(o: shared H) { o.xs.clear()\n    o.rows[0].clear()\n    o.m.clear() }\n"
WIPE += "func reset(var o: shared H) { o = shared H() }\nfunc now(f: func() -> Void) { f() }\n"
# Where the handle is: (globals, start of main or of the function, name).
HOLDERS = {
    "val": ("", "val h = shared H()\n    ", "h"),
    "var": ("", "var h = shared H()\n    ", "h"),
    "global val": ("val h: shared H = shared H()\n", "", "h"),
    "global var": ("var h: shared H = shared H()\n", "", "h"),
    "copy": ("", "val a = shared H()\n    val h = a\n    ", "h"),
    "parameter": (None, "", "h"),
}
# Who runs the function: %s the handle, %s the function.
ROUTES = {
    "method": "%s.walk(%s)", "handed": "%s.handed(%s)", "boxed": "%s.boxed(%s)",
    "function": "walk_f(%s, %s)", "over a method": "over(%s, %s)",
    "over a function": "over_f(%s, %s)", "wrapped": "wrapped(%s, %s)",
}
# The function is given the handle: the call, and whether the loop is over it.
FILLED = {
    "filled": "walk_p(%s, %s)", "filled over": "over_p(%s, %s)", "filled twice": "two(%s, %s, %s)",
    "filled method": "%s.walk_o(%s, %s)", "filled apply": "walk_ap(%s, %s)",
    "filled after": "after(%s, %s)", "filled apart": "apart(%s, %s, %s)",
    "loop here": "LOOP",
}
KNOWN = {
    # The change comes before the handle is pointed elsewhere.
    "change, then another object",
}


def head(kind):
    def loop(m):
        return LOOPS[kind][1] % (m.group(1), m.group(2))
    return re.sub(r"@LOOP\((\w+)\)\{ (.*?) \}(?=[ \n])", loop, HEAD) + WIPE


def whole(kind, holder, body, named=""):
    glob, start, _ = HOLDERS[holder]
    if glob is None:
        return "%s%sfunc go(h: shared H) {\n    %s\n}\nfunc main() {\n    go(shared H())\n}\n" % (head(kind), named, body)
    return "%s%s%sfunc main() {\n    %s%s\n}\n" % (head(kind), glob, named, start, body)


def programs():
    """(name, text, expected): True refused, False accepted, None as it runs."""
    for kind in LOOPS:
        for change, by_kind in CHANGES.items():
            if kind not in by_kind:
                continue
            want = True if change == "element" else None
            does = by_kind[kind]
            for holder in HOLDERS:
                if change not in ("clear", "read") and holder in ("var", "copy", "global val"):
                    continue
                for route, call in ROUTES.items():
                    if change not in ("clear", "assign") and route not in ("method", "function", "boxed"):
                        continue
                    lam = "func() { %s }" % does.replace("@", "h")
                    yield (kind, change, holder, route, "lambda"), whole(kind, holder, call % ("h", lam)), want
                    if route in ("method", "function", "over a method"):
                        yield ((kind, change, holder, route, "bound"),
                               whole(kind, holder, "val f = %s\n    %s" % (lam, call % ("h", "f"))), want)
                    if holder.startswith("global"):
                        yield ((kind, change, holder, route, "named"),
                               whole(kind, holder, call % ("h", "does"), "func does() { %s }\n" % does.replace("@", "h")), want)
                for route, call in FILLED.items():
                    if call == "LOOP":
                        text = LOOPS[kind][1] % ("h", "ap(%s, h)")
                    elif call.count("%s") == 3:
                        text = call.replace("%s", "h", 1)
                        text = text.replace("%s, %s", "%s, h", 1) if route == "filled method" else text.replace("%s", "h", 1)
                    else:
                        text = call.replace("%s", "h", 1)
                    if change not in ("clear", "assign", "read") and route not in ("filled", "filled method", "loop here"):
                        continue
                    after = want
                    if route == "filled after":
                        after = None if want is None else False
                    named = "func does(o: shared H) { %s }\n" % does.replace("@", "o")
                    yield ((kind, change, holder, route, "named"),
                           whole(kind, holder, text.replace("%s", "does"), named), after)
                    yield ((kind, change, holder, route, "lambda"),
                           whole(kind, holder, text.replace("%s", "func(o: shared H) { %s }" % does.replace("@", "o"))), after)
        # Another object of the type, and a handle that is pointed elsewhere.
        clear = CHANGES["clear"][kind]
        for holder in ("val", "global var"):
            for route, call in ROUTES.items():
                body = "val o = shared H()\n    " + call % ("h", "func() { %s }" % clear.replace("@", "o"))
                yield (kind, "another object", holder, route, "lambda"), whole(kind, holder, body), False
        for route in ("filled twice", "filled method", "filled apart"):
            for fn in ("named", "lambda"):
                given = "does" if fn == "named" else "func(o: shared H) { %s }" % clear.replace("@", "o")
                text = {"filled twice": "two(h, o, %s)", "filled method": "h.walk_o(%s, o)",
                        "filled apart": "apart(h, o, %s)"}[route] % given
                named = "func does(o: shared H) { %s }\n" % clear.replace("@", "o")
                yield ((kind, "another object", "val", route, fn),
                       whole(kind, "val", "val o = shared H()\n    " + text, named if fn == "named" else ""), False)
        for holder in ("var", "global var"):
            for route, call in ROUTES.items():
                for change, order in (("another object, then change", ("h = shared H()", clear.replace("@", "h"))),
                                      ("change, then another object", (clear.replace("@", "h"), "h = shared H()"))):
                    # By name, in a callee's `var` parameter, and in a lambda that runs there.
                    for how, sets in (("", "h = shared H()"), (" by reset", "reset(h)"),
                                      (" by a lambda", "now(func() { h = shared H() })")):
                        steps = tuple(sets if o == "h = shared H()" else o for o in order)
                        lam = "func() { %s\n        %s }" % steps
                        body = "val keep = h\n    %s\n    println(\"{keep.ys.len()}\")" % (call % ("h", lam))
                        yield (kind, change, holder, route, "lambda" + how), whole(kind, holder, body), None
                        if holder == "global var":
                            body = "val keep = h\n    %s\n    println(\"{keep.ys.len()}\")" % (call % ("h", "does"))
                            yield ((kind, change, holder, route, "named" + how),
                                   whole(kind, holder, body, "func does() { %s\n    %s }\n" % steps), None)
        # A lambda that is not run by the call assigns the handle.
        for how, sets in (("", "h = shared H()"), (" by reset", "reset(h)")):
            for route, call in ROUTES.items():
                body = "val r = func() { %s }\n    %s\n    r()" % (sets, call % ("h", "func() { %s }" % clear.replace("@", "h")))
                yield (kind, "assigned by another lambda" + how, "var", route, "lambda"), whole(kind, "var", body), None


# (A map whose entries are gone stops at the key the loop asks for.)
PIN = ("in use", "is still running", "key not found in map")


# The rule of the operands, not of the loop: a handle given for one parameter
# while the call changes something behind it, or points it elsewhere.
BATCH = 100
LENT = "is lent to this call, which changes it while the parameter still refers to it"


def renamed(kind, text, i):
    """The text of one program after its head, as the case `i` of a batch."""
    own = text[len(head(kind)):]
    own = re.sub(r"\bfunc main\b", "func case_%d" % i, own)
    own = re.sub(r"\b(go|does)(?=[(,)])", r"\1_%d" % i, own)
    if re.match(r"(val|var) h: shared H", own):
        own = re.sub(r"\bh\b(?!\")", "h_%d" % i, own)
    return own


def verdict(name, want, told, lent, stops, why=""):
    if want is None:
        want = stops
    elif stops and not want:
        return name, "TABLE", "said to be accepted, and it stops"
    if told == want:
        return name, "ok", ""
    if want and name[1] in KNOWN:
        return name, "known", ""
    if not want and lent:
        return name, "lent", ""
    return name, "ACCEPTED" if want else "REFUSED", why


def errors_of(out):
    """(line, code, message) of every error."""
    return [(int(m.group(3)), m.group(1), m.group(2)) for m in
            re.finditer(r"error\[(E\d+)\]: (.*)\n\s*--> .*?:(\d+):\d+", out)]


def batch(ironc, tmp, env, at, cases):
    """One source with every case as a function of its own: checked once in
    each mode, built once with the checker off, and run once for each case."""
    kind = cases[0][0][0]
    text, first = "import os\n" + head(kind), []
    for i, (_, body, _) in enumerate(cases):
        first.append(text.count("\n") + 1)
        text += renamed(kind, body, i)
    text += "func main() {\n    val which = OS.env_or(\"CASE\", \"\")\n"
    text += "".join('    if which == "%d" { case_%d() }\n' % (i, i) for i in range(len(cases))) + "}\n"
    src = os.path.join(tmp, "b%d.iron" % at)
    with open(src, "w") as f:
        f.write(text)
    last = text.count("\n", 0, text.index("func main() {\n    val which"))
    told = {}
    for mode in ("on", "strict"):
        r = subprocess.run([ironc, "check", "--borrow-check=" + mode, src], capture_output=True, text=True, env=env)
        got = {}
        for line, code, message in errors_of(r.stderr + r.stdout):
            if code != "E0377" or line < first[0] or line > last:
                return [(("batch", str(at)), "BROKEN", "%s:%d %s %s" % (src, line, code, message))]
            i = max(k for k in range(len(first)) if first[k] <= line)
            got.setdefault(i, []).append(message)
        if (r.returncode != 0) != bool(got):
            return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:300])]
        told[mode] = got
    out = src[:-5]
    r = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", out], capture_output=True, text=True, env=env)
    if r.returncode:
        return [(("batch", str(at)), "BROKEN", (r.stderr + r.stdout)[:300])]
    results = []
    for i, (name, _, want) in enumerate(cases):
        on, strict = told["on"].get(i), told["strict"].get(i)
        if bool(on) != bool(strict):
            results.append((name, "MODES", "%s %s" % (on, strict)))
            continue
        r = subprocess.run([out], capture_output=True, text=True, env=dict(env, CASE=str(i)))
        stops = r.returncode != 0
        if stops and not any(w in r.stderr for w in PIN):
            results.append((name, "BROKEN", r.stderr[:300]))
        elif not stops and not r.stdout:
            results.append((name, "BROKEN", "the case did not run"))
        else:
            results.append(verdict(name, want, bool(on), any(LENT in m for m in on or []), stops,
                                   "; ".join(on or [])))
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
        for name, text, _ in todo:
            print("== " + " / ".join(name))
            if a.only:
                print(text)
        return 0
    env = dict(os.environ, IRON_OFFLINE="1")
    batches = []
    for kind in LOOPS:
        mine = [x for x in todo if x[0][0] == kind]
        batches += [mine[i:i + BATCH] for i in range(0, len(mine), BATCH)]
    with tempfile.TemporaryDirectory() as tmp:
        with ThreadPoolExecutor(a.jobs) as pool:
            got = [g for part in pool.map(lambda b: batch(ironc, tmp, env, *b), enumerate(batches)) for g in part]
    bad = [g for g in got if g[1] not in ("ok", "known", "lent")]
    for name, what, why in bad[:40]:
        print(what, " / ".join(name), why)
    print("%d programs, %d left to the pin (known), %d refused by the operand rule, %d wrong" %
          (len(got), sum(g[1] == "known" for g in got), sum(g[1] == "lent" for g in got), len(bad)))
    if bad or not got:
        return 1
    print("callee_loop_given_matrix OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
