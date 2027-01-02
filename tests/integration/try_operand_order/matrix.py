#!/usr/bin/env python3
"""An operand before a `try` is read, and kept, before the `try` runs (#4359).

`g.unwrap().plus(try swap())` kept the pointer `unwrap` gave until the call
was made and read the value through it then: where `swap` replaces the box,
the call read freed memory. The call without the `try` reads the value where
the receiver is written and keeps it while the arguments run.

Each cell is an operation (a receiver, an argument, a list that is indexed,
reached through a pointer or a view), what its last operand does to what the
pointer leads to, and whether that operand gives an Ok or an Err. The oracle
is the same operation with a last operand that has no `try`: both print the
same, or both stop with the same message. A cell whose operand gives an Err
prints the error, releases what was kept (what the operand was read from can
be changed and freed afterwards), and leaks nothing. No cell reads freed
memory. Built with the borrow checker off: with it on the changes are refused,
and the cells that change nothing are built and run with it on as well.

    matrix.py IRONC [-j N] [--part K/N] [--only TEXT] [--keep DIR]
"""
import argparse, concurrent.futures, os, re, shutil, subprocess, sys, tempfile

VALGRIND = shutil.which("valgrind")

HERE = os.path.dirname(os.path.abspath(__file__))


def text_of(name):
    with open(os.path.join(HERE, name)) as f:
        return f.read()


HEAD = text_of("types.inc")

# name: (declaration of the global G, how it is filled, what the operand gives:
# an operation with @ for its last operand, after `;;` what is read when that
# is a statement, and the type of the function's
# parameter P when the operation is written in a function that is given one).
H = "Box[Hold](Hold(%d))"
S = "Box[Shape](Circle(%d))"
BOXH, BOXS = ("Box[Hold]", H), ("Box[Shape]", S)
SHAPES = {
    # receivers
    "interface": (BOXS, "G.unwrap().plus(@)"),
    "interface that is lent a list": (BOXS, "G.unwrap().with_list([1, 2], @)"),
    "object": (BOXH, "G.unwrap().plus(@)"),
    "field": (BOXH, "G.unwrap().s.plus(@)"),
    "interface field": (BOXH, "G.unwrap().i.plus(@)"),
    "optional field": (BOXH, "G.unwrap().opt_plus(@)"),
    "drop block": (BOXH, "G.unwrap().d.plus(@)"),
    "nocopy": (BOXH, "G.unwrap().n.plus(@)"),
    "handle in a field": (BOXH, "G.unwrap().h.plus(@)"),
    "part behind a handle in a field": (BOXH, "G.unwrap().hh.s.plus(@)"),
    "string": (BOXH, "G.unwrap().name.repeat(@ + 1)"),
    "element": (BOXH, "G.unwrap().cs[0].plus(@)"),
    "element by get": (BOXH, "G.unwrap().cs.get(0).plus(@)"),
    "element of interface": (BOXH, "G.unwrap().ss[0].plus(@)"),
    "element of an array": (BOXH, "G.unwrap().fx[1].plus(@)"),
    "method that changes": (BOXH, "G.unwrap().add(@)"),
    "interface method that changes": (BOXS, "G.unwrap().more(@)"),
    "field, method that changes": (BOXH, "G.unwrap().s.more(@)"),
    "function in a field": (BOXH, "G.unwrap().f(@)"),
    # operations of lists, tables and arrays
    "index": (BOXH, "G.unwrap().s.xs[@]"),
    "index of strings": (BOXH, "G.unwrap().names[@]"),
    "index, then a method": (BOXH, "G.unwrap().cs[@].plus(1)"),
    "index, then a field": (BOXH, "G.unwrap().cs[@].xs[0]"),
    "slice": (BOXH, "G.unwrap().s.xs[@..2].len()"),
    "contains": (BOXH, "G.unwrap().s.xs.contains(@)"),
    "contains, strings": (BOXH, "G.unwrap().names.contains(text(@))"),
    "push": (BOXH, "G.unwrap().s.pushed(@)"),
    "set": (BOXH, "G.unwrap().names.set(0, text(@)) ;; G.unwrap().names[0]"),
    "set, index": (BOXH, "G.unwrap().names.set(@, text(1)) ;; G.unwrap().names[0]"),
    "set, unchecked": (BOXH, "G.unwrap().names.set_unchecked(0, text(@)) ;; G.unwrap().names[0]"),
    "set, array": (BOXH, "G.unwrap().fx.set(one(), Circle(@)) ;; G.unwrap().fx[1].r"),
    "set, interface": (BOXH, "G.unwrap().ss.set(0, Circle(@)) ;; G.unwrap().ss[0].plus(1)"),
    "set, list in an element": (BOXH, "G.unwrap().cs[zero()].xs.set(0, @ + 1) ;; G.unwrap().cs[0].xs[0]"),
    "get or": (BOXH, "G.unwrap().m.get_or(5, @)"),
    "map": (BOXH, "G.unwrap().s.xs.map(adder(@))[0]"),
    "reduce": (BOXH, "G.unwrap().s.xs.reduce(@, func(a: Int, b: Int) -> Int { return a + b })"),
    # arguments
    "argument": (BOXH, "arg_c(G.unwrap().s, @)"),
    "argument, interface": (BOXH, "arg_i(G.unwrap().i, @)"),
    "argument, nocopy": (BOXH, "arg_n(G.unwrap().n, @)"),
    "argument, drop block": (BOXH, "arg_d(G.unwrap().d, @)"),
    "argument, list": (BOXH, "arg_l(G.unwrap().s.xs, @)"),
    "argument, string": (BOXH, "arg_s(G.unwrap().name, @)"),
    "argument, handle": (BOXH, "arg_h(G.unwrap().h, @)"),
    "argument, number": (BOXH, "add(G.unwrap().k, @)"),
    "argument, number that changes": (BOXH, "bump(G.unwrap().k, @)"),
    "argument, list that changes": (BOXH, "grown(G.unwrap().s.xs, @)"),
    "argument, pointer": (BOXH, "arg_p(G.unwrap(), @)"),
    "argument, function": (BOXH, "arg_f(G.unwrap().f, @)"),
    "argument of a method": (BOXH, "K.arg(G.unwrap().s, @)"),
    "argument of a function value": (BOXH, "fv(G.unwrap().s, @)"),
    "two arguments": (BOXH, "arg_cc(G.unwrap().s, G.unwrap().cs[0], @)"),
    "argument, then a call": (BOXH, "arg_cn(G.unwrap().s, @, one())"),
    "second argument": (BOXH, "arg_nc(one(), G.unwrap().s, @)"),
    "temporary, then argument": (BOXH, "arg_cc(Circle(2), G.unwrap().s, @)"),
    "receiver and argument": (BOXH, "G.unwrap().arg(G.unwrap().s, @)"),
    "argument, element": (BOXH, "arg_c(G.unwrap().cs[zero()], @)"),
    # operations that are not calls, and calls around the call
    "interpolation": (BOXH, "\"{G.unwrap().name} {@}\""),
    "sum": (BOXH, "G.unwrap().k + @"),
    "pair": (BOXH, "Pair(G.unwrap().name, @).show()"),
    "nested": (BOXH, "add(one(), G.unwrap().s.plus(@))"),
    "nested, text before": (BOXH, "arg_s(text(1), G.unwrap().s.plus(@))"),
    "nested, in a receiver": (BOXH, "G.unwrap().cs[G.unwrap().s.xs[@]].plus(1)"),
    "nested twice": (BOXH, "G.unwrap().s.plus(G.unwrap().cs[0].plus(@))"),
    "a short circuit": (BOXH, "G.unwrap().s.both(G.unwrap().k > 0 and @ == 0)"),
    "done before another try": (BOXH, "arg_c(G.unwrap().cs[@], 1) + @"),
    "done before another try, method": (BOXH, "K.arg(G.unwrap().cs[zero()], @) * G.unwrap().cs[@].plus(1)"),
    "done before another try, a later change": (BOXH, "arg_s(arg_s(G.unwrap().names[now(0)], @), now(1)) + text(@)"),
    "done before another try, a change after it": (BOXH, "arg_s(arg_s(P.names[@ * 0], now(1)), @)",
                                                   "G.unwrap()", "*unchecked Hold"),
    "set, try on the way": (BOXH, "G.unwrap().cs[@].xs.set(@, now(5)) ;; G.unwrap().cs[0].xs[0]"),
    "set, only the way tried": (BOXH, "G.unwrap().cs[@].xs.set(zero(), now(5)) ;; G.unwrap().cs[0].xs[0]"),
    "a later call": (BOXH, "G.unwrap().s.plus(@) + one()"),
    "two, both tried": (BOXH, "G.unwrap().s.two(@, now(2))"),
    "in a construction": (BOXH, "Pair(text(2), G.unwrap().s.plus(@)).show()"),
    "index in a construction": (BOXH, "Pair(text(2), G.unwrap().s.xs[@]).show()"),
    "slice in an argument": (BOXH, "arg_l(G.unwrap().s.xs[@..1], 1)"),
    # a pointer or a view that has a name
    "pointer": (BOXH, "P.plus(@)", "G.unwrap()", "*unchecked Hold"),
    "pointer, field": (BOXH, "P.s.plus(@)", "G.unwrap()", "*unchecked Hold"),
    "pointer, interface": (BOXS, "P.plus(@)", "G.unwrap()", "*unchecked Shape"),
    "pointer, index": (BOXH, "P.s.xs[@]", "G.unwrap()", "*unchecked Hold"),
    "pointer as an argument": (BOXH, "arg_p(P, @)", "G.unwrap()", "*unchecked Hold"),
    "checked pointer": (("Hold", "Hold(%d)"), "P.plus(@)", "G.at()", "*Circle"),
    "pointer to a global": (("Hold", "Hold(%d)"), "P.s.plus(@)", "Ptr.of(G)", "*unchecked Hold"),
    "view": (("[Circle]", "[Circle(%d)]"), "P[0].plus(@)", "G.view()", "View[Circle]"),
    "unnamed view": (("[Circle]", "[Circle(%d)]"), "G.view()[0].plus(@)"),
    "handle out of a list": (("[shared Hold]", "[shared Hold(%d)]"), "G[zero()].plus(@)"),
    "part behind a handle out of a list": (("[shared Hold]", "[shared Hold(%d)]"), "G[zero()].s.plus(@)"),
}
# What the last operand does before it gives 0: what it assigns or changes.
# An operation that is given the address behind the pointer reads freed memory
# without a `try` as well, where the box is replaced (#4363): nothing to compare.
KNOWN = ("object", "nocopy", "optional field", "method that changes", "interface method that changes",
         "field, method that changes", "push", "set, interface", "get or",
         "argument, pointer", "argument, number that changes",
         "argument, list that changes", "pointer", "pointer as an argument")
# The handle is read before the `try`, and the object behind it when the call
# runs (manual 9.1.2): the twin stops, and this is what is read with the `try`.
AFTER = {("handle out of a list", "replace"): "Ok 3031\n",
         ("part behind a handle out of a list", "replace"): "Ok 3003\n",
         ("part behind a handle out of a list", "write"): "Ok 9070\n",
         ("part behind a handle out of a list", "grow"): "Ok 3003\n"}
CHANGES = ("nothing", "replace", "write", "grow")
# (What replaces or grows a list under a view of it is refused in every build.)
VIEWS = ("view", "unnamed view")
TAIL = {"Box[Shape]": "G.unwrap().more(1)", "Box[Hold]": "G.unwrap().grow()", "Hold": "G.grow()",
        "[Circle]": "G.push(Circle(5))", "[shared Hold]": "G[0].grow()"}
WRITE = {"Box[Shape]": "G.unwrap().write()", "Box[Hold]": "G.unwrap().write()", "Hold": "G.write()",
         "[Circle]": "G[0].write()", "[shared Hold]": "G[0].write()"}


def change(i, what):
    (kind, value) = SHAPES[i][0]
    return {"nothing": "", "replace": "G = " + value % 8, "write": WRITE[kind], "grow": TAIL[kind]}[what]


def changes_of(name, changes):
    return [c for c in changes if name not in VIEWS or c in ("nothing", "write")]


def program(names, changes):
    src, calls = ["import os\n" + HEAD], []
    for i, name in enumerate(names):
        shape = SHAPES[name]
        kind, value = shape[0]
        op = shape[1]
        g = "g%d" % i
        fill = lambda t: re.sub(r"\bG\b", g, t)
        src.append("var %s: %s = %s" % (g, kind, value % 3))
        src.append(fill("func reset%d() {\n    G = %s\n    %s\n}" % (i, value % 3, TAIL[kind])))
        src.append(fill("func set%d() { G = %s }" % (i, value % 3)))
        for what in changes_of(name, changes):
            for end in ("plain", "ok", "err"):
                c = "%d_%s_%s" % (i, what, end)
                last = "a%s()" % c if end == "plain" else "(try a%s())" % c
                gives = {"plain": "return 0", "ok": "return Result.Ok(0)", "err": "return Result.Err(text(4))"}[end]
                src.append(fill("func a%s() -> %s {\n    %s\n    %s\n}" % (
                    c, "Int" if end == "plain" else "Result[Int, String]", change(name, what), gives)))
                before, _, expr = op.replace("@", last).rpartition(" ;; ")
                before = "    %s\n" % before if before else ""
                params = given = ""
                if len(shape) > 2:
                    params, given = "P: " + shape[3], fill(shape[2])
                src.append(fill("func r%s(%s) -> Result[String, String] {\n%s    val v = %s\n"
                                "    return Result.Ok(\"{v}\")\n}" % (c, params, before, expr)))
                calls.append("    if cells.contains(\",%s,\") {\n        println(\"%s:\")\n        set%d()\n        show(r%s(%s))\n        reset%d()\n    }" % (
                    c, c, i, c, given, i))
    return "\n".join(src) + "\nfunc main() {\n    val cells = OS.env_or(\"CELLS\", \"\")\n" + "\n".join(calls) + \
        "\n    println(\"end:\")\n}\n"


def build(ironc, where, tag, source, mode):
    path, exe = os.path.join(where, tag + ".iron"), os.path.join(where, tag)
    with open(path, "w") as f:
        f.write(source)
    b = subprocess.run([ironc, "build", "--dev", "--borrow-check=" + mode, path, "-o", exe],
                       capture_output=True, text=True, timeout=400)
    return exe, (b.stdout + b.stderr if b.returncode else "")


def run(exe, cells, valgrind=True):
    """What each of `cells` printed, how the program stopped, and what
    valgrind found."""
    cmd = [exe]
    if VALGRIND and valgrind:
        cmd = [VALGRIND, "-q", "--error-exitcode=9", "--leak-check=full", "--errors-for-leak-kinds=definite"] + cmd
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300,
                       env=dict(os.environ, CELLS=",%s," % ",".join(cells)))
    parts = re.split(r"(?m)^(\w+):\n", r.stdout)
    printed = dict(zip(parts[1::2], parts[2::2]))
    stop = re.search(r"(?m)^iron: .*$", r.stderr)
    bad = re.search(r"Invalid (read|write|free)|uninitialised|definitely lost", r.stderr)
    if stop and bad and bad.group(0) == "definitely lost":
        bad = None                                    # (the program ended where it stopped)
    if not stop and not bad and (r.returncode or "end" not in printed):
        bad = re.match(r"(?s).*", "exit code %d: %s" % (r.returncode, r.stderr[-500:]))
    return printed, stop.group(0) if stop else "", bad and (bad.group(0) + "\n" + r.stderr[:1500]) or ""


def check(job):
    """One program: the cells of the operations `group`."""
    ironc, where, group, changes, mode, tag = job
    exe, error = build(ironc, where, tag, program(group, changes), mode)
    if error:
        return ["%s does not build: %s" % (tag, error[:3000])], 0, 0
    fails, ran, stopping, quiet = [], 0, [], []
    for i, name in enumerate(group):
        for what in changes_of(name, changes):
            cell, label = "%d_%s_" % (i, what), "%s, %s, --borrow-check=%s" % (name, what, mode)
            if name in KNOWN and what == "replace":
                quiet.append((cell, label, "known"))
                continue
            printed, stop, bad = run(exe, [cell + "plain"], valgrind=False)
            after = AFTER.get((name, what))
            (stopping if stop and not after else quiet).append((cell, label, after or stop))
            if what == "nothing" and stop:
                fails.append("%s: the twin stops: %s" % (label, stop))
    ends = ("plain", "ok", "err")
    # What does not stop runs in one process, and one by one where that fails.
    which = lambda want: ends[2:] if want == "known" else ends[1:] if want else ends
    printed, stop, bad = run(exe, [c + e for c, _, want in quiet for e in which(want)])
    for cell, label, want in quiet:
        ran += len(which(want))
        if stop or bad:
            printed = {}
            for e in which(want):
                one, stop1, bad1 = run(exe, [cell + e])
                printed.update(one)
                if stop1 or bad1:
                    fails.append("%s, %s: %s" % (label, e, stop1 or bad1))
        plain, ok, err = (printed.get(cell + e) for e in ends)
        if want and want != "known":
            plain = want
        if plain != ok:
            fails.append("%s: with `try` %r, without %r" % (label, ok, plain))
        if err != "Err a text that is long enough 4\n":
            fails.append("%s: an Err gives %r" % (label, err))
    if bad and not fails:
        fails.append("%s: %s" % (tag, bad))
    for cell, label, want in stopping:
        for e in ends:
            ran += 1
            printed, stop, bad = run(exe, [cell + e])
            if bad or stop != want:
                fails.append("%s, %s: stops with %r, without `try` %r %s" % (label, e, stop, want, bad))
    return fails, ran, len(stopping)


def whole(ironc, where, name, head):
    """A program with one output: what it prints is in NAME.expected."""
    exe, error = build(ironc, where, name, head + text_of(name + ".inc"), "off")
    if error:
        return ["%s.inc does not build: %s" % (name, error[:3000])]
    cmd = [VALGRIND, "-q", "--error-exitcode=9", "--leak-check=full"] if VALGRIND else []
    r = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300)
    if r.returncode or r.stdout != text_of(name + ".expected"):
        return ["%s.inc: exit code %d\n%s\n%s" % (name, r.returncode, r.stdout, r.stderr[:2000])]
    return []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--only", default="")
    ap.add_argument("--keep")
    ap.add_argument("--part", default="1/1")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split("/"))
    names = [n for n in SHAPES if a.only in n][part - 1::parts]
    where = a.keep or tempfile.mkdtemp()
    os.makedirs(where, exist_ok=True)
    fails, ran, stopped = [], 0, 0
    try:
        if part == 1:
            # Every kind of statement, and the order operands are evaluated in.
            fails += whole(ironc, where, "statements", HEAD) + whole(ironc, where, "order", "")
        jobs = []
        # (an unchecked pointer is refused in what the checker checks, E0374)
        checked = [n for n in names if "unwrap" not in SHAPES[n][1] and "unchecked" not in SHAPES[n][-1]]
        for mode, of, changes in (("off", names, CHANGES), ("on", checked, CHANGES[:1])):
            n = a.j if mode == "off" else 1
            jobs += [(ironc, where, of[k::n], changes, mode, "%s%d" % (mode, k)) for k in range(n) if of[k::n]]
        with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
            for wrong, n, stops in pool.map(check, jobs):
                fails += wrong
                ran += n
                stopped += stops
    finally:
        if not a.keep:
            shutil.rmtree(where, ignore_errors=True)
    for f in fails:
        print("FAIL " + f)
    if fails:
        print("try_operand_order: %d wrong of %d runs" % (len(fails), ran))
        return 1
    print("try_operand_order OK: %d operations, %d runs, %d changes stop%s" % (
        len(names), ran, stopped, "" if VALGRIND else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
