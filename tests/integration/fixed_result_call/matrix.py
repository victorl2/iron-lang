#!/usr/bin/env python3
"""A call of a readonly function that returns an array of fixed size (#2790).

A `readonly` function or method whose result is an array of fixed size or a
bounded vector writes that result through a pointer its caller hands it: the
C function is `void f(T *_sret, args...)`. Before #2790 the call of such a
function was written by a path of its own, which printed every argument as a
plain expression and stopped: the list of an element lent to a `*T` or `?*T`
parameter was not pinned, and nothing else the ordinary path does for a call
happened either (the pins of a place given to a `var` parameter, the receiver
by its address, a handle read for a parameter that takes the object, a value
converted to the interface of its parameter, a list literal kept on the
stack). A build without the checker of an accepted program read freed memory.

The form of the result is the only thing that may differ between such a call
and any other. So this writes, for every combination of

  lent     what the call is given: an element of a growable list to `*T`,
           to `?*T`, to a `var` parameter, as the receiver; a field of an
           element to a `var` parameter; an object behind a heap handle as
           the receiver and as an argument; an object for a parameter of
           interface type; a list literal, a list and a string; an element
           of a bounded vector and the value of an optional to a `var`
           parameter; as the receiver also an object behind a shared
           handle, an object with a nocopy part (which is given by its
           address) alone and in a list, and the accessor of a pub field
           of such a type (#2799)
  callee   a readonly method, a method of a generic object, a pure method,
           a method reached through an interface (a value, an element of a
           list of interface values), a method called in a lambda that
           returns its result
  change   the callee changes the place it was lent from before it reads
           what it was lent, or it does not
  use      the result is bound, or read where the call is written

the program three times, with the result an array of fixed size (`arr`), a
bounded vector (`bvec`) and an object of three numbers (`obj`), and requires

  * the same verdict of `check`, `--borrow-check=on` and
    `--borrow-check=strict` for the three;
  * the same outcome of a build without the checker run under valgrind: the same
    output, the same stop or none, and no invalid read;
  * of a program whose callee changes the list under an element pointer, a
    stop (the reference alone would let a gap that all three share pass).

A heap handle given to an object parameter through an interface does not
compile with any result (#2984): that cell is left out.

A lambda written in such a method and returning such an array is one group
more (`inner`): it is called through its closure and has no form of its own.

One program more calls such methods of a library built on its own (`iron
build`, the program packed with the stub): the caller knows the form of the
result from the stub alone.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--flavor FLAG] [--expect-open] [--verdicts]

--stride N takes every Nth group of three. --flavor gives every build a
flag (--release, --debug, --no-optimize); the suite runs the unchecked build. --expect-open is for a compiler
from before #2790: differences are counted and are no failure. --verdicts
prints the outcome of every program.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

RESULTS = ("arr", "bvec", "obj")

PRELUDE = """func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    var n: Int
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
    }
}
object R3 {
    val a: Int
    val b: Int
    val c: Int
}
interface Named {
    readonly func nm() -> Int
}
object Nm impl Named {
    val k: Int
    readonly func nm() -> Int { return self.k }
}
var xs: [Holder] = [Holder(1), Holder(2)]
func pad(n0: Int) -> Int {
    var n = n0
    for i in range(3) { n += i }
    if n > 100 { n -= 100 }
    return n
}
"""

# What the callee does to the place it was lent from before it reads.
CHANGES = {
    "list": "    for i in range(40) { xs.push(Holder(i)) }\n",
    "none": "    val quiet = pad(1)\n",
}


def res_type(result):
    return {"arr": "[Int; 3]", "bvec": "[Int; <=3]", "obj": "R3"}[result]


def ret(result, a, b, c, ind="        "):
    if result == "arr":
        return f"{ind}return [{a}, {b}, {c}]\n"
    if result == "obj":
        return f"{ind}return R3({a}, {b}, {c})\n"
    return (f"{ind}var out: [Int; <=3]\n{ind}out.push({a})\n{ind}out.push({b})\n"
            f"{ind}out.push({c})\n{ind}return out\n")


def read(result, v, i):
    return f"{v}.{'abc'[i]}" if result == "obj" else f"{v}[{i}]"


# lent: (parameter list, expression for the first number of the result,
#        extra statement in the body after the change, argument, setup lines
#        of main, change kinds that apply, callee kinds that apply)
LENT = {
    "ptr":      dict(params="p: *Holder", first="p.note.len()", arg="xs[0]"),
    "optptr":   dict(params="p: ?*Holder", first="count(p)", arg="xs[0]",
                     extra="func count(p: ?*Holder) -> Int {\n    if p != null { return p.note.len() }\n    return 0\n}\n"),
    "var":      dict(params="var h: Holder", first="h.note.len()", arg="xs[0]",
                     body="        h.n += 1\n", after='    println("n {xs[0].n}")\n'),
    "varfield": dict(params="var n: Int", first="n", arg="xs[0].n"),
    "heaparg":  dict(params="h: Holder", first="h.note.len()", arg="hh",
                     setup="    val hh = heap Holder(3)\n    defer free hh\n", changes=("none",)),
    "iface":    dict(params="n: Named", first="n.nm()", arg="Nm(4)", changes=("none",)),
    "literal":  dict(params="ys: [Int]", first="ys.len() + ys[1]", arg="[1, 2, 3]", changes=("none",)),
    "list":     dict(params="ys: [Int], s: String", first="ys.len() + s.len()", arg='nums, "abc"',
                     setup="    val nums = [4, 5, 6, 7]\n", changes=("none",)),
    "bvecelem": dict(params="var h: Holder", first="h.note.len()", arg="bv[0]",
                     setup="    var bv: [Holder; <=4]\n    bv.push(Holder(5))\n",
                     body="        h.n += 1\n", after='    println("n {bv[0].n}")\n', changes=("none",)),
    "optvalue": dict(params="var h: Holder", first="h.note.len()", arg="oh",
                     setup="    var oh: Holder? = Holder(6)\n    if oh != null {\n",
                     body="        h.n += 1\n", after='    println("n {oh.n}")\n    }\n', changes=("none",)),
}

CALLEES = ("method", "generic", "pure", "interface", "ifaceelem", "lambda")
USES = ("bound", "inline")


def program(lent, callee, change, use, result):
    L = LENT[lent]
    rt = res_type(result)
    body = CHANGES[change] .replace("    ", "        ", 1) + L.get("body", "")
    extra = L.get("extra", "")
    out = [PRELUDE, extra]
    if callee in ("method", "pure", "lambda"):
        word = "pure" if callee == "pure" else "readonly"
        out.append(f"object Tool {{\n    val k: Int\n    {word} func take({L['params']}) -> {rt} {{\n"
                   f"{body}{ret(result, L['first'], 'self.k', '0')}    }}\n}}\n")
        make, call = "    val t = Tool(1)\n", f"t.take({L['arg']})"
        if callee == "lambda":
            # The call is written in a lambda, which hands the result on.
            make += f"    val f = func() -> {rt} {{ return {call} }}\n"
            call = "f()"
    elif callee == "generic":
        out.append(f"object Tool[T] {{\n    val k: T\n    val one: Int\n    readonly func take({L['params']}) -> {rt} {{\n"
                   f"{body}{ret(result, L['first'], 'self.one', '0')}    }}\n}}\n")
        make, call = '    val t = Tool[String]("g", 1)\n', f"t.take({L['arg']})"
    else:
        out.append(f"interface Taker {{\n    readonly func take({L['params']}) -> {rt}\n}}\n"
                   f"object Tool impl Taker {{\n    val k: Int\n    readonly func take({L['params']}) -> {rt} {{\n"
                   f"{body}{ret(result, L['first'], 'self.k', '0')}    }}\n}}\n"
                   f"object Other impl Taker {{\n    val k: Int\n    readonly func take({L['params']}) -> {rt} {{\n"
                   f"{ret(result, '0', 'self.k', '0')}    }}\n}}\n"
                   "func pick(i: Int) -> Taker {\n    if i > 5 { return Other(2) }\n    return Tool(1)\n}\n")
        make, call = "    val t = pick(1)\n", f"t.take({L['arg']})"
        if callee == "ifaceelem":
            make, call = "    val ts: [Taker] = [Tool(1), Other(2)]\n", f"ts[0].take({L['arg']})"
    out.append("func main() {\n" + make + L.get("setup", ""))
    if use == "bound":
        out.append(f"    val a = {call}\n    println(\"{{{read(result, 'a', 0)}}} {{{read(result, 'a', 1)}}}\")\n")
    else:
        out.append(f"    println(\"{{{read(result, call, 0)}}}\")\n")
    out.append(L.get("after", "") + '    println("end {xs.len()}")\n}\n')
    return "".join(out)


def receiver_program(kind, change, use, result):
    """The receiver itself is what is lent (the shapes of #2799 too)."""
    rt = res_type(result)
    grow = 'items.push(Item("another item with text on the heap", i))'
    body = CHANGES[change].replace("    ", "        ", 1).replace("xs.push(Holder(i))", grow)
    nocopy = kind in ("recvnocopy", "recvnocopyelem")
    getter = kind in ("getter", "gettershared")
    token = ("nocopy object Token {\n    var n: Int\n    init(n: Int) { self.n = n }\n"
             "    drop { println(\"drop {self.n}\") }\n}\n") if nocopy else ""
    value = {"arr": "[n, n + 1, 0]", "bvec": "[n, n + 1, 0]", "obj": "R3(n, n + 1, 0)"}[result]
    holder = (f"{token}object Item {{\n    var note: String\n    var n: Int\n    pub var kept: {rt}\n"
              + ("    var tok: Token\n" if nocopy else "") +
              "    init(note: String, n: Int) {\n        self.note = note\n        self.n = n\n"
              f"        self.kept = {value}\n"
              + ("        self.tok = Token(n)\n" if nocopy else "") + "    }\n"
              f"    readonly func take() -> {rt} {{\n{body}"
              f"{ret(result, 'self.note.len()', 'self.n', '0')}    }}\n}}\n")
    text = '"an item whose text is on the heap", 3'
    head = "var items: [Item] = []\n"
    if kind in ("recvelem", "recvnocopyelem"):
        setup, recv = f"    items.push(Item({text}))\n", "items[0]"
    elif kind == "recvheap":
        setup, recv = f"    val hi = heap Item({text})\n    defer free hi\n", "hi"
    elif kind in ("recvshared", "gettershared"):
        setup, recv = f"    val hi = shared Item({text})\n", "hi"
    else:
        setup, recv = f"    var hi = Item({text})\n", "hi"
    out = [PRELUDE, head, holder, "func main() {\n", setup]
    call = f"{recv}.kept()" if getter else f"{recv}.take()"
    if use == "bound":
        out.append(f"    val a = {call}\n    println(\"{{{read(result, 'a', 0)}}} {{{read(result, 'a', 1)}}}\")\n")
    else:
        out.append(f"    println(\"{{{read(result, call, 0)}}}\")\n")
    out.append('    println("end {items.len()}")\n}\n')
    return "".join(out)


def inner_program(shape, size, result):
    """A lambda written in a readonly method returns the array. It is called
    through its closure, so it has the form of any other lambda, whatever
    the method it is written in. An array of one number is the size at
    which the mismatch crashed on x86-64 (larger ones ran by accident)."""
    n = 1 if size == "one" else 3
    rt = {"arr": f"[Int; {n}]", "bvec": f"[Int; <={n}]", "obj": "R3"}[result]
    if result == "obj":
        made = "return R3(j + 5, 0, 0)"
    elif result == "arr":
        made = "return [" + ", ".join(["j + 5"] + ["0"] * (n - 1)) + "]"
    else:
        made = f"var out: [Int; <={n}]\n            out.push(j + 5)\n            return out"
    first = "r.a" if result == "obj" else "r[0]"
    use = {"local": "val r = f(i)", "given": "val r = apply(f, i)",
           "listed": f"val fs: [func(Int) -> {rt}] = [f]\n        val r = fs[0](i)"}[shape]
    return (PRELUDE +
            f"func apply(f: func(Int) -> {rt}, v: Int) -> {rt} {{ return f(v) }}\n"
            "object Tool {\n    val k: Int\n    readonly func a(i: Int) -> Int {\n"
            f"        val f = func(j: Int) -> {rt} {{\n            {made}\n        }}\n"
            f"        {use}\n        return {first} + self.k\n    }}\n}}\n"
            'func main() {\n    val t = Tool(1)\n    println("{t.a(3)}")\n    println("end {xs.len()}")\n}\n')


RECEIVERS = (("recvelem", tuple(CHANGES)), ("recvnocopyelem", tuple(CHANGES)), ("recvheap", ("none",)),
             ("recvshared", ("none",)), ("recvnocopy", ("none",)), ("getter", ("none",)),
             ("gettershared", ("none",)))

# A cell that fails for a cause of its own, with any result: the issue.
OPEN = {}


def matrix():
    """[(group name, must_stop, {result: source})]"""
    groups = []
    for lent, L in LENT.items():
        for callee in CALLEES:
            if callee == "lambda" and lent not in ("iface", "literal"):
                continue    # (the lambda would capture the list or the local)
            if callee == "pure" and lent not in ("heaparg", "literal"):
                continue    # (a pure method writes nothing and calls pure methods only)
            if f"{lent}_{callee.replace('ifaceelem', 'interface')}" in OPEN:
                continue
            for change in L.get("changes", tuple(CHANGES)):
                for use in USES:
                    name = f"{lent}_{callee}_{change}_{use}"
                    stop = change == "list" and lent in ("ptr", "optptr")
                    groups.append((name, stop, {r: program(lent, callee, change, use, r) for r in RESULTS}))
    for shape in ("local", "given", "listed"):
        for size in ("one", "three"):
            groups.append((f"inner_{shape}_{size}", False,
                           {r: inner_program(shape, size, r) for r in RESULTS}))
    for kind, changes in RECEIVERS:
        for change in changes:
            for use in USES:
                name = f"{kind}_method_{change}_{use}"
                groups.append((name, False, {r: receiver_program(kind, change, use, r) for r in RESULTS}))
    return groups


LIBRARY = """pub object Holder {
    pub var n: Int
    pub init(i: Int) { self.n = i + 40 }
}
pub interface Job {
    readonly func dims(k: Int) -> [Int; 3]
}
pub object Tool impl Job {
    pub val k: Int
    pub init(k: Int) { self.k = k }
    pub readonly func take(p: *Holder) -> [Int; 3] {
        return [p.n, self.k, 0]
    }
    pub readonly func vec(a: Int) -> [Int; <=3] {
        var out: [Int; <=3]
        out.push(a)
        out.push(self.k)
        return out
    }
    pub readonly func dims(k: Int) -> [Int; 3] { return [k, self.k, 5] }
}
pub func make() -> Job { return Tool(3) }
"""

LIBRARY_USER = """func main() {
    val t = Tool(1)
    val xs: [Holder] = [Holder(1), Holder(2)]
    val a = t.take(xs[0])
    val v = t.vec(8)
    println("{a[0]} {a[1]} {v[0]} {v.len()}")
    val j = make()
    println("{j.dims(4)[0]} {j.dims(4)[2]} {t.dims(9)[1]}")
}
"""
LIBRARY_OUTPUT = ["41 1 8 2", "4 5 1"]


def library_cell(ironc, work, have_valgrind):
    """None, or what went wrong."""
    iron = os.path.join(os.path.dirname(ironc), "iron")
    if not os.path.exists(iron):
        return f"no iron next to {ironc}"
    lib = os.path.join(work, "library", "trio")
    os.makedirs(os.path.join(lib, "src"))
    with open(os.path.join(lib, "iron.toml"), "w") as f:
        f.write('[package]\nname = "trio"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(lib, "src", "lib.iron"), "w") as f:
        f.write(LIBRARY)
    env = dict(os.environ, PATH=os.path.dirname(ironc) + os.pathsep + os.environ.get("PATH", ""))
    p = subprocess.run([iron, "build", "--borrow-check=off"], cwd=lib, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, errors="replace", env=env, timeout=600)
    stub = os.path.join(lib, "target", "trio.iron-stub")
    if p.returncode != 0 or not os.path.exists(stub):
        return "the library does not build: " + p.stdout.strip()[-300:]
    with open(stub) as f:
        text = f.read()
    top = os.path.dirname(lib)
    with open(os.path.join(top, "user_package.iron"), "w") as f:
        f.write(f'-- @file: "trio.iron-stub" @line: 1 @lines: {len(text.splitlines())}\n{text}'
                f'-- @file: "user.iron" @line: 1\n{LIBRARY_USER}')
    rc, out = run([ironc, "build", "--borrow-check=off", *FLAVOR, "--packed-source", "user_package.iron", "-Ltrio/target", "-ltrio",
                   "-o", "user.bin"], top)
    if rc != 0:
        return "the program does not build against the library: " + out.strip()[-300:]
    exe = os.path.join(top, "user.bin")
    rc, out = run(["valgrind", "-q", "--error-exitcode=99", exe] if have_valgrind else [exe], top)
    if rc != 0 or out.splitlines() != LIBRARY_OUTPUT:
        return f"the program built against the library: rc={rc} {out.splitlines()!r}, expected {LIBRARY_OUTPUT!r}"
    return None


CODE = re.compile(r"\b(E\d{4})\b")


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout, text=True, errors="replace")
        return p.returncode, p.stdout
    except subprocess.TimeoutExpired:
        return "timeout", ""


FLAVOR = []      # --flavor: a flag for every `ironc build` (--release, --debug, --no-optimize)


def outcome(ironc, work, name, src, have_valgrind):
    path = os.path.join(work, name + ".iron")
    with open(path, "w") as f:
        f.write(src)
    verdicts = []
    for mode in (("--borrow-check=off",), ("--borrow-check=on",), ("--borrow-check=strict",)):
        rc, out = run([ironc, "check", *mode, path], work)
        verdicts.append("ok" if rc == 0 else ",".join(sorted(set(CODE.findall(out)))) or f"rc{rc}")
    if verdicts[0] != "ok":
        return tuple(verdicts), "not built"
    exe = os.path.join(work, name + ".bin")
    rc, out = run([ironc, "build", "--borrow-check=off", *FLAVOR, path, "-o", exe], work)
    if rc != 0 or not os.path.exists(exe):
        return tuple(verdicts), "BUILD FAILED: " + out.strip()[-300:]
    cmd = ["valgrind", "-q", "--error-exitcode=99", exe] if have_valgrind else [exe]
    rc, out = run(cmd, work)
    lines = [l for l in out.splitlines() if not l.startswith("==")]
    invalid = sum(1 for l in out.splitlines() if l.startswith("==") and ("Invalid " in l or "uninitialised" in l))
    if any(l.startswith("iron:") for l in lines):
        first = next(l for l in lines if l.startswith("iron:"))
        printed = [l for l in lines[:lines.index(first)]]
        text = "stop: " + first + " after " + repr(printed)
    else:
        text = f"rc={rc} " + repr(lines)
    if invalid:
        text = f"INVALID READS ({invalid}) " + text
    return tuple(verdicts), text


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs, stride, only = 4, 1, None
    listing = "--list" in args
    expect_open = "--expect-open" in args
    show = "--verdicts" in args
    for i, a in enumerate(args):
        if a == "-j":
            jobs = int(args[i + 1])
        if a == "--stride":
            stride = int(args[i + 1])
        if a == "--only":
            only = args[i + 1]
        if a == "--flavor":
            FLAVOR.append(args[i + 1])
    groups = matrix()
    if only:
        groups = [g for g in groups if only in g[0]]
    groups = groups[::stride]
    if listing:
        for name, stop, _ in groups:
            print(name, "stop" if stop else "")
        print(f"{len(groups)} groups, {3 * len(groups)} programs")
        return 0
    have_valgrind = shutil.which("valgrind") is not None
    if not have_valgrind and os.environ.get("IRON_REQUIRE_VALGRIND"):
        print("fixed_result_call_matrix FAILED: valgrind is required and missing")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    tasks = [(name, r, src[r]) for name, _, src in groups for r in RESULTS]
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        got = list(ex.map(lambda t: outcome(ironc, work, f"{t[0]}.{t[1]}", t[2], have_valgrind), tasks))
    by = {(t[0], t[1]): g for t, g in zip(tasks, got)}
    bad = []
    for name, stop, _ in groups:
        ref = by[(name, "obj")]
        if show:
            for r in RESULTS:
                print(f"{name}.{r}: {by[(name, r)]}")
        if ref[0][0] != "ok" or "BUILD FAILED" in ref[1] or "INVALID" in ref[1]:
            bad.append(f"{name}.obj: the reference itself is wrong: {ref}")
            continue
        if stop and not ref[1].startswith("stop:"):
            bad.append(f"{name}.obj: must stop, got {ref[1]}")
        for r in ("arr", "bvec"):
            g = by[(name, r)]
            if g != ref:
                bad.append(f"{name}.{r}: {g}\n    with an object result: {ref}")
    total = len(tasks)
    if not only:
        total += 1
        wrong = library_cell(ironc, work, have_valgrind)
        if wrong:
            bad.append("library: " + wrong)
    note = "" if have_valgrind else " (no valgrind: runs not checked for invalid reads)"
    if bad:
        for b in bad:
            print("DIFFERENT", b)
        if expect_open:
            print(f"fixed_result_call_matrix OPEN: {len(bad)} of {total} programs differ{note}")
            return 0
        print(f"fixed_result_call_matrix FAILED: {len(bad)} differences in {total} programs{note}")
        return 1
    print(f"fixed_result_call_matrix OK: {total} programs in {len(groups)} groups{note}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
