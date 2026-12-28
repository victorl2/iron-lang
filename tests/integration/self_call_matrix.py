#!/usr/bin/env python3
"""A function that is entered again before it has read everything (#3453).

LLVM turns a function that calls itself into a loop, also when the way back
goes through functions it has inlined, and gets three things wrong: an
argument read after the call is the next call's, the caller's own variable is
written, and a function that only reads memory runs too early. The compiler
must leave the loop to LLVM only where none of them can happen.

One program for each way back into the function; in each, every type of
argument with everything that may be read late. The expected values are
worked out here, not taken from another build.

usage: self_call_matrix.py IRONC [--keep DIR] [--way NAME] [FLAGS ...]
FLAGS are given to every build in place of the usual list of modes.
"""
import os
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

DECLS = """object One { val tag: Int }
object Two {
    val tag: Int
    val b: Int
}
object Three {
    val tag: Int
    val b: Int
    val c: Int
}
object Five {
    val tag: Int
    val b: Int
    val c: Int
    val d: Float
    val e: Int
}
object Real { val w: Float }
enum Kind {
    Empty,
    Full(Int, Int, Int),
}
var g = 0
var h = 0
//iron:noinline
func peek() -> Int { return g * 3 + h }
func pad(n: Int) -> String {
    var s = ""
    for i in range(n) { s = s + "x" }
    return s
}
"""


class Arg:
    """A type of argument. `made` is the value with tag x, `read` sets `k` to
    the tag of `t`. `more` and `rest` are parameters beside `t` and what a
    call gives for them."""

    def __init__(self, name, type_, made, read="var k = t.tag", more="", rest="", first=None):
        self.name, self.type, self.made, self.read = name, type_, made, read
        self.more, self.rest, self.first = more, rest, first or rest

    def params(self):
        return f"n: Int{self.more}, t: {self.type}"

    def next(self):          # the arguments of the call a function makes
        return f"n - 1{self.rest}, {self.made('n + 100')}"

    def again(self):         # those of a function that passes its own on
        return f"n{self.rest}, t"

    def start(self, tag):    # those of the first call
        return f"3{self.first}, {self.made(str(tag))}"


SEVEN = "".join(f", p{i}: Int" for i in range(7))
ARGS = [
    Arg("int", "Int", lambda x: f"{x}", "var k = t"),
    Arg("one", "One", lambda x: f"One({x})"),
    Arg("two", "Two", lambda x: f"Two({x}, 1)"),
    Arg("three", "Three", lambda x: f"Three({x}, 1, 2)"),
    Arg("five", "Five", lambda x: f"Five({x}, 1, 2, 0.5, 3)"),
    Arg("real", "Real", lambda x: f"Real(Float({x}))", "var k = Int(t.w)"),
    Arg("tuple", "(Int, Int, Int)", lambda x: f"({x}, 1, 2)", "val (k, k1, k2) = t"),
    Arg("optional", "Three?", lambda x: f"Three({x}, 1, 2)",
        "var k = 0 - 1\n    if t != null { k = t.tag }"),
    Arg("payload", "Kind", lambda x: f"Kind.Full({x}, 1, 2)",
        "var k = 0 - 1\n    match t {\n        Kind.Empty -> { k = 0 - 2 }\n"
        "        Kind.Full(x, y, z) -> { k = x }\n    }"),
    Arg("array", "[Int; 3]", lambda x: f"[{x}, 1, 2]", "var k = t[0]"),
    Arg("list", "[Int]", lambda x: f"[{x}, 1, 2]", "var k = t[0]"),
    Arg("text", "String", lambda x: f"pad({x})", "var k = t.len()"),
    # Past the registers: seven integers before the object.
    Arg("late_two", "Two", lambda x: f"Two({x}, 1)", more=SEVEN,
        rest="".join(f", p{i}" for i in range(7)), first=", 0" * 7),
    Arg("late_three", "Three", lambda x: f"Three({x}, 1, 2)", more=SEVEN,
        rest="".join(f", p{i}" for i in range(7)), first=", 0" * 7),
]

# What the function does with the value of the call, and what it returns for
# n = 3 and the tag 5. The tags of the calls after it are 103, 102, 101.
AFTER = {
    # its own argument, read after the call
    "own": ("val v = {call}\n    {read}\n    if k == 5 {{ return 0 }}\n    return n", 0),
    "sum": ("val v = {call}\n    {read}\n    return v + k", 7 + 5 + 103 + 102),
    # memory the call has written, read by a function that is not inlined
    "peek": ("val v = {call}\n    return peek()", 0),
    "both": ("val v = {call}\n    {read}\n    return peek() + k", 5),
    # the same, before a second call
    "twice": ("val v = {call}\n    val p = peek()\n    {read}\n    return {call} + p + k",
              7 + 5 + 103 + 102),
    # the call is last: the caller's own variable must stay as it is
    "last": ("{read}\n    if k == 0 {{ return 1 }}\n    return {call}", 7),
    "plus": ("{read}\n    return k + {call}", 7 + 5 + 103 + 102),
}


def func(name, a, after, call, extra="", generic=""):
    body = AFTER[after][0].format(call=call, read=a.read)
    return (f"func {name}{generic}({a.params()}{extra}) -> Int {{\n    g = n\n"
            f"    if n <= 0 {{ return 7 }}\n    {body}\n}}\n")


def pass_on(name, a, call, bound=False):
    body = f"val v = {call}\n    return v" if bound else f"return {call}"
    return f"func {name}({a.params()}) -> Int {{\n    {body}\n}}\n"


# A way back gives the program text of one case and the function that starts it.
def way_self(f, a, after):
    return func(f, a, after, f"{f}({a.next()})"), f"{f}({{}})"


def way_two(f, a, after):
    return (func(f, a, after, f"{f}_b({a.next()})") + pass_on(f"{f}_b", a, f"{f}({a.again()})"),
            f"{f}({{}})")


def way_three(f, a, after):
    return (func(f, a, after, f"{f}_b({a.next()})") +
            pass_on(f"{f}_b", a, f"{f}_c({a.again()})", bound=True) +
            pass_on(f"{f}_c", a, f"{f}({a.again()})"), f"{f}_c({{}})")


def way_method(f, a, after):
    t = f.capitalize()
    return (func(f, a, after, f"{t}(1).step({a.next()})") +
            f"object {t} {{\n    val z: Int\n    func step({a.params()}) -> Int {{\n"
            f"        return {f}({a.again()})\n    }}\n}}\n", f"{f}({{}})")


def way_generic(f, a, after):
    call = f"{f}({a.next()}, o)"
    return func(f, a, after, call, extra=", o: T", generic="[T]"), f"{f}({{}}, 1.5)"


def way_value(f, a, after):
    types = a.params().split(", t: ")[0].count(":")
    sig = f"func({', '.join(['Int'] * types + [a.type])}) -> Int"
    again = a.again()
    return (func(f, a, after, f"next({a.next()})", extra=f", next: {sig}") +
            pass_on(f"{f}_hop", a, f"{f}({again}, {f}_hop)"), f"{f}({{}}, {f}_hop)")


def way_closure(f, a, after):
    types = a.params().split(", t: ")[0].count(":")
    sig = f"func({', '.join(['Int'] * types + [a.type])}) -> Int"
    inner = func(f, a, after, f"next({a.next()})")
    head, body = inner.split("    g = n\n")
    bind = (f"    val next: {sig} = func({a.params()}) -> Int {{\n"
            f"        return {f}({a.again()})\n    }}\n")
    return head + bind + "    g = n\n" + body, f"{f}({{}})"


def way_interface(f, a, after):
    t = f.capitalize()
    objects = "".join(
        f"object {t}{k} impl {t} {{\n    val z: Int\n    val y: Int\n    val x: Int\n"
        f"    func step({a.params()}) -> Int {{ return {f}({a.again()}) }}\n}}\n"
        for k in "AB")
    body = func(f, a, after, f"way.step({a.next()})")
    head, rest = body.split("    g = n\n")
    pick = f"    var way: {t} = {t}A(1, 2, 3)\n    if n % 2 == 0 {{ way = {t}B(1, 2, 3) }}\n"
    return (f"interface {t} {{\n    func step({a.params()}) -> Int\n}}\n" + objects +
            head + pick + "    g = n\n" + rest, f"{f}({{}})")


def way_spawn(f, a, after):
    call = "await task"
    body = func(f, a, after, call)
    head, rest = body.split("    if n <= 0 { return 7 }\n")
    task = f"    val task = spawn(\"again\") {{ return {f}({a.next()}) }}\n"
    return head + "    if n <= 0 { return 7 }\n" + task + rest, f"{f}({{}})"


WAYS = {name[4:]: way for name, way in list(globals().items()) if name.startswith("way_")}


def program(way):
    text, main, want = [DECLS], [], []
    for a in ARGS:
        for after, (_, value) in AFTER.items():
            if way == "spawn" and after == "twice":
                continue   # (a task is awaited once)
            f = f"{a.name}_{after}"
            source, start = WAYS[way](f, a, after)
            text.append(source)
            # The caller reads its own variable after the call.
            made = a.start(5).rsplit(a.made("5"), 1)[0] + "t"
            text.append(f"func run_{f}() -> String {{\n    val t: {a.type} = {a.made('5')}\n"
                        f"    val r = {start.format(made)}\n    {a.read}\n"
                        f"    return \"{{r}} {{k}}\"\n}}\n")
            main.append(f"    println(\"{f} {{run_{f}()}}\")")
            want.append(f"{f} {value} 5")
    # Views and pointers are of variables of the caller: they have no value to make.
    text.append(extra_program(way))
    main.append("    extra()")
    want.extend(EXTRA[way][1] if way in EXTRA else [])
    return "\n".join(text) + "\nfunc main() {\n" + "\n".join(main) + "\n}\n", want


def view_case(second):
    """`t` is empty and `u` has two elements: the calls get `u` for `t`."""
    params = "n: Int, a: Int, b: Int, c: Int, d: Int, t: View[Int], u: View[Int]"
    call = "view_two" if second else "view_own"
    text = (f"func view_own({params}) -> Int {{\n    g = n\n    if n <= 0 {{ return a + b + c + d }}\n"
            f"    val v = {call}(n - 1, a, b, c, d, u, u)\n    if t.len() == 0 {{ return 0 }}\n"
            f"    return n\n}}\n")
    if second:
        text += f"func view_two({params}) -> Int {{ return view_own(n, a, b, c, d, t, u) }}\n"
    return text + ("func extra() {\n    val none: [Int] = []\n    val some = [1, 2]\n"
                   "    println(\"view {view_own(2, 0, 0, 0, 0, none.view(), some.view())}\")\n}\n")


# `==` on an enum that holds itself: the comparison is written by the compiler.
CHAIN = """enum Chain {
    End(Int),
    Link(Int, Chain),
}
func chain(n: Int, last: Int) -> Chain {
    var c = Chain.End(last)
    for i in range(n) { c = Chain.Link(i, c) }
    return c
}
func head(c: Chain) -> Int {
    match c {
        Chain.End(v) -> { return 0 - v }
        Chain.Link(v, rest) -> { return v }
    }
}
func compared(a: Chain, b: Chain) -> Int {
    val same = a == b
    if same { return head(a) * 10 + head(b) }
    return 0 - head(a) * 10 - head(b)
}
func extra() {
    println("chain {compared(chain(5, 1), chain(5, 1))} {compared(chain(5, 1), chain(5, 2))}")
}
"""
EXTRA = {"self": (view_case(False), ["view 0"]), "two": (view_case(True), ["view 0"]),
         "method": (CHAIN, ["chain 44 -44"])}


def extra_program(way):
    return EXTRA[way][0] if way in EXTRA else "func extra() {}\n"


MODES = [[], ["--release"], ["--no-optimize"], ["--debug"], ["--borrow-check=on"],
         ["--release", "--borrow-check=on"]]


def check(ironc, way, flags, where):
    source, want = program(way)
    d = os.path.join(where, way + "".join(flags).replace("-", "_").replace("=", "_"))
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, f"{way}.iron")
    with open(path, "w") as f:
        f.write(source)
    label = " ".join([way] + flags)
    built = subprocess.run([ironc, "build", *flags, path, "-o", os.path.join(d, "out")], cwd=d,
                           capture_output=True, text=True, timeout=1200)
    if built.returncode:
        return [f"{label}: does not build\n{(built.stdout + built.stderr)[:1200]}"], 0
    ran = subprocess.run([os.path.join(d, "out")], capture_output=True, text=True, timeout=600)
    got = ran.stdout.splitlines()
    bad = [f"{label}: {g!r}, want {w!r}" for g, w in zip(got, want) if g != w]
    if ran.returncode or len(got) != len(want):
        bad.append(f"{label}: exit {ran.returncode}, {len(got)} of {len(want)} lines\n{ran.stderr[:500]}")
    return bad, len(want)


def main():
    args = sys.argv[1:]
    ironc = os.path.abspath(args.pop(0))
    keep = way = None
    while args and args[0] in ("--keep", "--way"):
        if args.pop(0) == "--keep":
            keep = os.path.abspath(args.pop(0))
        else:
            way = args.pop(0)
    modes = [args] if args else MODES
    with tempfile.TemporaryDirectory() as tmp:
        # (The tasks write a global without a lock, which the checker refuses;
        # each is awaited before the next one starts.)
        jobs = [(w, m if w != "spawn" else m + ["--no-borrow-check"])
                for w in WAYS if way in (None, w) for m in modes
                if w != "spawn" or "--borrow-check=on" not in m]
        with ThreadPoolExecutor(2) as pool:
            results = list(pool.map(lambda j: check(ironc, j[0], j[1], keep or tmp), jobs))
    bad = [line for r in results for line in r[0]]
    print("\n".join(bad[:60]))
    print(f"{sum(r[1] for r in results)} results in {len(jobs)} builds, {len(bad)} wrong")
    sys.exit(1 if bad or not jobs else 0)


if __name__ == "__main__":
    main()
