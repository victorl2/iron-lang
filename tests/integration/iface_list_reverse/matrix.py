#!/usr/bin/env python3
"""reverse() and push() of a list of interface values while one of its
elements is in use (#2884).

The element of such a list is given to a `var` parameter, or to a method
that changes it, by its position, and a reverse gives the position to
another element. The stop of the reverse used to be written where the code
of the build lent an element anywhere, and fired under any pin of the list:
a loop over the list stopped because of a call after it, and a list whose
element a library had lent was reversed under it. Now the pin of the list
says whether an element is lent by its position at that moment.

Every program is accepted in the default mode, lends an element somewhere
(so the old rule stopped the ones that run) and is built twice, as one
program and with the library (LIB) as a build of its own. The matrix:

  USES     what is using the element: `lent` ones stop at a reverse of two
           elements or more, the others run. A push that fits runs under
           all of them; one that has to grow the list stops under all of
           them but the value lent to a call and the subject of an arm,
           which follow the list.
  PLACES   where the list is kept. (`captured` is a local list the lambda
           borrows, which only a callee that does not keep it may be
           given: not a library, nor a method called on the element.)
  LAYOUTS  the implementor in the interface value or in its column.

What a program that runs prints is compared with a model: a use goes on
with the element it started with, wherever the reverse put it.

usage: matrix.py IRONC [--jobs N] [--only SUBSTRING] [--no-valgrind]
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

STOP = "list changed while a pointer to one of its elements is in use"

LIB = """
pub func name(i: Int) -> String { return "name number {i} long enough for the heap" }
pub interface Order {
    readonly func label() -> String
    func mark()
    func mark_by(n: Int)
    func mark_after(f: func() -> Void)
    func mark_other(var o: Order, f: func() -> Void)
}
pub object Limit impl Order {
    pub var tag: String
%(pad)s
    pub init(tag: String) {
        self.tag = tag
%(padinit)s
    }
    pub readonly func label() -> String { return "L:" + self.tag }
    pub func mark() { self.tag = self.tag + "!" }
    pub func mark_by(n: Int) { if n > 0 { self.tag = self.tag + "!" } }
    pub func mark_after(f: func() -> Void) {
        f()
        self.tag = self.tag + "!"
    }
    pub func mark_other(var o: Order, f: func() -> Void) {
        f()
        o.mark()
    }
}
pub object Market impl Order {
    pub var tag: String
    pub var k: Int
    pub init(tag: String) {
        self.tag = tag
        self.k = 0
    }
    pub readonly func label() -> String { return "M:" + self.tag }
    pub func mark() { self.tag = self.tag + "!" }
    pub func mark_by(n: Int) { if n > 0 { self.tag = self.tag + "!" } }
    pub func mark_after(f: func() -> Void) {
        f()
        self.tag = self.tag + "!"
    }
    pub func mark_other(var o: Order, f: func() -> Void) {
        f()
        o.mark()
    }
}
pub object Desk {
    pub var n: Int
    pub init() { self.n = 0 }
    pub func handle(var o: Order, f: func() -> Void) {
        f()
        o.mark()
        self.n += 1
    }
}
pub func change(var o: Order, f: func() -> Void) {
    f()
    o.mark()
}
pub func pass_on(var o: Order, f: func() -> Void) { change(o, f) }
pub func run_on(var o: Order, f: func() -> Void) { o.mark_after(f) }
pub func replace(var o: Order, f: func() -> Void) {
    f()
    o = Market(name(7))
}
pub func second(n: Int, var o: Order, f: func() -> Void) {
    f()
    if n > 0 { o.mark() }
}
pub func through(p: *Order, f: func() -> Void) {
    f()
    println(p.label())
}
pub func show(o: Order, f: func() -> Void) {
    f()
    println(o.label())
}
pub func by_var(var xs: [Order], f: func() -> Void) { change(xs[0], f) }
pub func by_pass(var xs: [Order], f: func() -> Void) { pass_on(xs[0], f) }
pub func by_run_on(var xs: [Order], f: func() -> Void) { run_on(xs[0], f) }
pub func by_replace(var xs: [Order], f: func() -> Void) { replace(xs[0], f) }
pub func by_second(var xs: [Order], f: func() -> Void) { second(xs.len(), xs[0], f) }
pub func by_pointer(var xs: [Order], f: func() -> Void) { through(xs[0], f) }
pub func by_object(var xs: [Order], f: func() -> Void) {
    var d = Desk()
    d.handle(xs[0], f)
}
pub func by_iface_method(var xs: [Order], f: func() -> Void) {
    var m = Market(name(8))
    m.mark_other(xs[0], f)
}
pub func by_receiver(var xs: [Order], f: func() -> Void) { xs[0].mark_after(f) }
pub func by_loop_and_receiver(var xs: [Order], f: func() -> Void) {
    var i = 0
    for x in xs {
        if i == 0 { xs[0].mark_after(f) }
        println(x.label())
        i += 1
    }
}
pub func by_loop(var xs: [Order], f: func() -> Void) {
    var i = 0
    for x in xs {
        if i == 0 { f() }
        println(x.label())
        i += 1
        if i == 2 { break }
    }
}
pub func by_loop_then_lend(var xs: [Order], f: func() -> Void) {
    var i = 0
    for x in xs {
        if i == 0 {
            f()
            xs[0].mark()
            xs[xs.len() - 1].mark()
        }
        println(x.label())
        i += 1
        if i == 2 { break }
    }
}
pub func by_arm(var xs: [Order], f: func() -> Void) {
    match xs[0] {
        Limit(l) -> {
            f()
            println("limit " + l.tag)
        }
        Market(m) -> {
            f()
            println("market " + m.tag)
        }
    }
}
pub func by_value(var xs: [Order], f: func() -> Void) { show(xs[0], f) }
pub func count(f: func() -> Void) -> Int {
    f()
    return 1
}
pub func mark_n(var o: Order, n: Int) { if n > 0 { o.mark() } }
pub func read_n(p: *Order, n: Int) { if n > 0 { println(p.label()) } }
pub func by_later_operand(var xs: [Order], f: func() -> Void) { mark_n(xs[0], count(f)) }
pub func by_pointer_operand(var xs: [Order], f: func() -> Void) { read_n(xs[0], count(f)) }
pub func by_receiver_operand(var xs: [Order], f: func() -> Void) { xs[0].mark_by(count(f)) }
pub func by_ended(var xs: [Order], f: func() -> Void) {
    xs[0].mark()
    f()
}
"""

# name -> (lent by position, the call of the library)
USES = {
    "var": True, "pass": True, "run_on": True, "replace": True, "second": True,
    "pointer": True, "object": True, "iface_method": True, "receiver": True,
    "loop_and_receiver": True, "later_operand": True, "pointer_operand": True, "receiver_operand": True,
    "loop": False, "loop_then_lend": False, "arm": False, "value": False, "ended": False,
}
# name -> (declarations, statements that make it, the place)
MAKE = "[Limit(name(1)), Market(name(2)), Limit(name(3))]"
PLACES = {
    "global": ("var os: [Order] = " + MAKE, "", "os"),
    "field": ("object Book {\n    var os: [Order]\n    init() { self.os = %s }\n}\nvar b: Book = Book()" % MAKE, "", "b.os"),
    "handle": ("object Book {\n    var os: [Order]\n    init() { self.os = %s }\n}\nvar b: shared Book = shared Book()" % MAKE, "", "b.os"),
    "list_of_lists": ("var ls: [[Order]] = []", "    ls.push(%s)\n" % MAKE, "ls[0]"),
    "captured": (None, "", "os"),
}
LAYOUTS = {"small": ("", ""),
           "large": ("\n".join("    pub var p%d: Int" % i for i in range(12)),
                     "\n".join("        self.p%d = %d" % (i, i) for i in range(12)))}


class E:
    def __init__(self, kind, n):
        self.kind, self.tag = kind, "name number %d long enough for the heap" % n

    def label(self):
        return self.kind[0] + ":" + self.tag


def model(use, change):
    """What the program prints, or None where it stops."""
    if (change == "reverse" and USES[use]) or (change == "grow" and use not in ("value", "arm", "ended")):
        return None
    xs = [E("Limit", 1), E("Market", 2), E("Limit", 3)]
    out = []

    def f():
        if change == "reverse":
            xs.reverse()
        else:
            for k in range(1 if change == "push" else 40):
                xs.append(E("Limit", 9))

    def mark(e):
        e.tag += "!"
    if use in ("loop", "loop_then_lend", "loop_and_receiver"):
        first = xs[0]           # (a push adds no round)
        if use == "loop_and_receiver":
            f()
            mark(first)
        else:
            f()
            if use == "loop_then_lend":
                mark(xs[0])
                mark(xs[-1])
        out.append(first.label())
        out += [x.label() for x in (xs[1:3] if use == "loop_and_receiver" else xs[1:2])]
    elif use == "arm":
        t = xs[0]
        f()
        out.append(t.kind.lower() + " " + t.tag)
    elif use in ("value", "pointer", "pointer_operand"):
        t = xs[0]
        f()
        out.append(t.label())
    elif use == "ended":
        mark(xs[0])
        f()
    elif use == "replace":
        f()
        xs[0] = E("Market", 7)
    else:
        t = xs[0]
        f()
        mark(t)
    out += [x.label() for x in xs]
    return "\n".join(out) + "\n"


def program(use, change, place):
    decl, make, at = PLACES[place]
    act = {"reverse": "%s.reverse()" % at,
           "push": "%s.push(Limit(name(9)))" % at,
           "grow": "for j in range(40) { %s.push(Limit(name(9))) }" % at}[change]
    # (A push that fits: the arrays of a list start with room for 8.)
    show = "    for x in %s { println(x.label()) }\n" % at
    if place == "captured":
        return "func main() {\n    var os: [Order] = %s\n    by_%s(os, func() -> Void { %s })\n%s}\n" % (
            MAKE, use, act, show)
    return "%s\nfunc f() { %s }\nfunc main() {\n%s    by_%s(%s, f)\n%s}\n" % (decl, act, make, use, at, show)


def one_source(lib):
    return "\n".join(l.replace("    pub ", "    ", 1) if l.startswith("    pub ") else
                     l[4:] if l.startswith("pub ") else l for l in lib.split("\n"))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--only", default="")
    ap.add_argument("--no-valgrind", action="store_true")
    ap.add_argument("--keep", help="write the programs here and stop")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    iron = os.path.join(os.path.dirname(ironc), "iron")
    env = dict(os.environ, IRON_OFFLINE="1", PATH=os.path.dirname(ironc) + os.pathsep + os.environ["PATH"])
    vg = [] if a.no_valgrind or not shutil.which("valgrind") else [
        "valgrind", "-q", "--error-exitcode=77", "--leak-check=full", "--errors-for-leak-kinds=definite"]
    work = tempfile.mkdtemp(prefix="iface_list_reverse_")

    def run(cmd, cwd):
        return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=300)
    try:
        libs = {}
        for layout, (pad, padinit) in LAYOUTS.items():
            lib = LIB % {"pad": pad, "padinit": padinit}
            d = os.path.join(work, layout)
            os.makedirs(os.path.join(d, "src"))
            open(os.path.join(d, "iron.toml"), "w").write(
                '[package]\nname = "wares"\nversion = "0.1.0"\nentry = "src/lib.iron"\ntype = "lib"\n')
            open(os.path.join(d, "src", "lib.iron"), "w").write(lib)
            r = run([iron, "build", "--borrow-check=off"], d)
            stub = os.path.join(d, "target", "wares.iron-stub")
            if r.returncode or not os.path.exists(stub):
                sys.exit("FAIL: the library does not build (%s)\n%s%s" % (layout, r.stdout, r.stderr))
            libs[layout] = (lib, open(stub).read(), os.path.join(d, "target"))

        def cell(job):
            use, change, place, layout, build = job
            name = "_".join(job)
            lib, stub, target = libs[layout]
            body = program(use, change, place)
            src = os.path.join(work, name + ".iron")
            args = [src, "-o", os.path.join(work, name + ".bin")]
            if build == "one":
                open(src, "w").write(one_source(lib) + body)
            else:
                open(src, "w").write('-- @file: "wares.iron-stub" @line: 1 @lines: %d\n%s-- @file: "%s.iron" @line: 1\n%s'
                                     % (stub.count("\n"), stub, name, body))
                args = ["--packed-source"] + args + ["-L" + target, "-lwares"]
            r = run([ironc, "build", "--borrow-check=off"] + args, work)
            if r.returncode:
                return "%s: does not build\n%s%s" % (name, r.stdout[:1500], r.stderr[:1500])
            r = run(vg + [args[args.index("-o") + 1]], work)
            os.remove(args[args.index("-o") + 1])
            want = model(use, change)
            if "Invalid" in r.stderr or "uninitialised" in r.stderr:
                return "%s: memory error\n%s" % (name, r.stderr[:1200])
            if want is None:
                return None if STOP in r.stderr and r.returncode else "%s: not stopped\n%s%s" % (
                    name, r.stdout[:600], r.stderr[:600])
            if r.returncode or r.stdout != want:
                return "%s: exit %d\n--- printed\n%s--- expected\n%s%s" % (
                    name, r.returncode, r.stdout[:900], want, r.stderr[:600])
            return None
        jobs = [(u, c, p, l, b) for u in USES for c in ("reverse", "push", "grow") for p in PLACES
                for l in LAYOUTS for b in ("one", "lib")
                # The other places and the growth differ in nothing the
                # layout or the build decides.
                if (c == "reverse" or (p == "global" and l == "small")) and
                not (p == "captured" and (b == "lib" or u in ("run_on", "receiver", "loop_and_receiver")))]
        jobs = [j for j in jobs if a.only in "_".join(j)]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [r for r in ex.map(cell, jobs) if r]
        for b in bad:
            print("FAIL " + b)
        stops = sum(model(j[0], j[1]) is None for j in jobs)
        print("iface_list_reverse: %d of %d programs as expected (%d run, %d stop)"
              % (len(jobs) - len(bad), len(jobs), len(jobs) - stops, stops))
        return 1 if bad or not jobs else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
