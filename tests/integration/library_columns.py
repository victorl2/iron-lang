#!/usr/bin/env python3
"""Lists kept in columns across a library boundary (#3117, #3164).

`[T]` and `[T, layout: soa]` are one type, and the list value says which it
is. A library and the program that links it are two builds, so neither sees
whether the other keeps some list of `T` in columns (in two thirds of the
programs only one of them does). Each cell hands a list,
or one element of it, over the boundary in one way, for one kind of element,
with the list made by the program or by the library.

The cells of one kind and one source are the functions of one program. It is
built three times: against the library's stub and archive, as one program
with the library's source, and with `layout: soa` taken out of the program
and the library. All three must print the same. The stub build also runs
under valgrind when that is installed.

usage: library_columns.py IRON [--release] [--no-valgrind]
"""
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

# The kinds of element: declaration, `make(n)` and `show(x)`.
KINDS = {
    "Num": ("""pub object Num {
    pub var a: Int
    pub var b: Float
    pub var c: Bool
    pub init(a: Int) {
        self.a = a
        self.b = 0.5
        self.c = a % 2 == 0
    }
    pub func bump(n: Int) { self.a = self.a + n }
    pub readonly func show() -> String { return "{self.a}/{self.b}/{self.c}" }
}""",),
    "Text": ("""pub object Text {
    pub var a: Int
    pub var s: String
    pub init(a: Int) {
        self.a = a
        self.s = "text {a} long enough to be on the heap"
    }
    pub func bump(n: Int) {
        self.a = self.a + n
        self.s = "bumped {self.a} long enough to be on the heap"
    }
    pub readonly func show() -> String { return "{self.a}/{self.s}" }
}""",),
    # A part that is an object, a list and an interface value.
    "Deep": ("""pub interface Mark {
    readonly func word() -> String
}
pub object Dot impl Mark {
    pub val s: String
    pub readonly func word() -> String { return self.s }
}
pub object Bar impl Mark {
    pub val n: Int
    pub readonly func word() -> String { return "bar{self.n}" }
}
pub object Leaf {
    pub var s: String
    pub init(n: Int) { self.s = "leaf {n} long enough to be on the heap" }
}
pub object Deep {
    pub var c: Bool
    pub var a: Int
    var leaf: Leaf
    var more: [Leaf]
    var mark: Mark
    pub init(a: Int) {
        self.c = true
        self.a = a
        self.leaf = Leaf(a)
        self.more = [Leaf(a + 1), Leaf(a + 2)]
        self.mark = Dot("dot {a} long enough to be on the heap")
    }
    pub func bump(n: Int) {
        self.a = self.a + n
        self.leaf = Leaf(self.a)
        self.more.push(Leaf(n))
        self.mark = Bar(n)
    }
    pub readonly func show() -> String {
        return "{self.a}/{self.leaf.s}/{self.more.len()}/{self.more[0].s}/{self.mark.word()}"
    }
}""",),
    # An implementor: its glue is reached through the interface as well.
    "Impl": ("""pub interface Shown {
    readonly func show() -> String
    func bump(n: Int)
}
pub object Impl impl Shown {
    pub var a: Int
    pub var s: String
    pub init(a: Int) {
        self.a = a
        self.s = "impl {a} long enough to be on the heap"
    }
    pub func bump(n: Int) {
        self.a = self.a + n
        self.s = "bumped {self.a} long enough to be on the heap"
    }
    pub readonly func show() -> String { return "{self.a}/{self.s}" }
}
pub object Other impl Shown {
    pub var a: Int
    pub init(a: Int) { self.a = a }
    pub func bump(n: Int) { self.a = self.a - n }
    pub readonly func show() -> String { return "other{self.a}" }
}
pub func via(var s: Shown) { s.bump(5) }""",),
}

LIBRARY = """
pub func each(xs: [K]) -> String {
    var t = ""
    for x in xs { t = t + x.show() + ";" }
    return t
}
pub func at(xs: [K], i: Int) -> String { return xs[i].show() }
pub func part(xs: [K]) -> Int {
    var t = 0
    for i in range(xs.len()) { t = t + xs[i].a }
    return t
}
pub func copied(xs: [K]) -> [K] { return xs.copy() }
pub func middle(xs: [K]) -> [K] { return xs[1..3].copy() }
pub func edit(var xs: [K]) {
    xs.push(K(50))
    xs.insert(0, K(51))
    xs.remove(1)
    xs[1] = K(52)
    xs[2].a = 53
    xs[2].bump(1)
    xs.reverse()
}
pub func last(var xs: [K]) -> K { return xs.pop() }
pub func fresh(n: Int) -> [K] {
    var xs: [K, layout: soa] = []
    for i in range(n) { xs.push(K(i + 20)) }
    return xs
}
pub func whole(var x: K) { x = K(70) }
pub func field(var x: K) { x.a = 71 }
pub func method(var x: K) { x.bump(3) }
pub func read(x: K) -> String { return x.show() }
pub func swap2(var x: K, var y: K) {
    val t = x.copy()
    x = y.copy()
    y = t.copy()
}
pub func run(f: func() -> Void) { f() }
pub func inside(var x: K) { run(func() { x = K(72) }) }
pub func nested(xss: [[K]]) -> String {
    var t = ""
    for xs in xss { t = t + each(xs) + "|" }
    return t
}
pub func maybe(xs: [K]?) -> String {
    if xs != null { return each(xs) }
    return "none"
}
pub object Store {
    var xs: [K, layout: soa]
    pub init() { self.xs = [K(30), K(31), K(32)] }
    pub func add(x: K) { self.xs.push(x.copy()) }
    pub func set(var ys: [K]) { self.xs = ys.take() }
    pub func out() -> [K] { return self.xs.take() }
    pub readonly func show() -> String { return each(self.xs) }
}
pub var shelf: [K, layout: soa] = [K(40), K(41), K(42)]
pub func turn() { shelf.reverse() }
"""

# The ways a list or an element crosses. `xs` is the list, L its type.
WAYS = {
    "loop": 'println(each(xs))',
    "index": 'println(at(xs, 2))',
    "field_read": 'println("{part(xs)}")',
    "copy_back": 'var ys = copied(xs)\n    ys[1].bump(4)\n    println(each(ys))\n    println(each(xs))',
    "slice_back": 'val ys = middle(xs)\n    for y in ys { println(y.show()) }',
    "filtered": 'val ys = copied(xs).filter(func(x: K) -> Bool { return x.a > 1 })\n    println("{ys.len()} {ys[0].show()}")',
    "edit": 'edit(xs)\n    for x in xs { println(x.show()) }',
    "pop": 'val x = last(xs)\n    println("{x.show()} {xs.len()} {each(xs)}")',
    "whole": 'whole(xs[1])\n    println(each(xs))',
    "field_write": 'field(xs[1])\n    println(each(xs))',
    "method": 'method(xs[1])\n    println(each(xs))',
    "by_value": 'println(read(xs[1]))',
    "two_rows": 'swap2(xs[0], xs[2])\n    println(each(xs))',
    "captured_there": 'inside(xs[1])\n    println(each(xs))',
    "own_global": 'run(change)\n    whole(mine[0])\n    println(each(mine))',
    "loop_var": 'for x in xs { println(read(x)) }',
    "nested": 'var xss: [[K]] = [xs.copy(), [K(9)]]\n    println(nested(xss))\n    whole(xss[0][1])\n    println(nested(xss))',
    "optional": 'val o: [K]? = xs.copy()\n    println(maybe(o))',
    "stored": 'var s = Store()\n    s.add(xs[1])\n    println(s.show())\n    var ys = s.out()\n    whole(ys[0])\n    ys[1].bump(2)\n'
              '    s.set(ys)\n    println(s.show())\n    s.set(xs)\n    println(s.show())\n    for x in s.out() { println(x.show()) }',
    "global": 'turn()\n    println(shelf[0].show())\n    whole(shelf[1])\n    shelf.push(xs[0].copy())\n    println(each(shelf))',
    "task": 'val h = spawn("t") { return each(xs) }\n    println(await h)',
}
ONLY = {
    "interface": ("Impl", 'via(xs[1])\n    println(each(xs))'),
    "interface_list": ("Impl", 'var ss: [Shown] = [xs[0].copy(), Other(3)]\n    via(ss[0])\n    println("{ss[0].show()} {ss[1].show()}")'),
}
# A global of the program, changed by a function the library calls.
APP = """var mine: [K, layout: soa] = [K(5), K(6)]
func change() { mine[1] = K(73) }
"""
# Who writes `layout: soa`: in `here` the library has no such list, in
# `there` the program has none, and in `both` each has some.
SOA = ", layout: soa"
SOURCES = {
    "here": "var xs: [K, layout: soa] = [K(0), K(1), K(2), K(3)]",
    "there": "var xs = fresh(4)",
    "both": "var xs = fresh(4)",
}


def spell(text, kind):
    return re.sub(r"\bK\b", kind, text)


def sh(cmd, cwd, timeout=300):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def main():
    argv = sys.argv[1:]
    iron = os.path.abspath(argv[0])
    ironc = os.path.join(os.path.dirname(iron), "ironc")
    os.environ["PATH"] = os.path.dirname(iron) + os.pathsep + os.environ["PATH"]
    flags = ["--release"] if "--release" in argv else []
    grind = shutil.which("valgrind") if "--no-valgrind" not in argv else None
    work = tempfile.mkdtemp(prefix="iron-library-columns-")
    libs, cells = {}, []
    for kind in KINDS:
        ways = dict(WAYS)
        ways.update({w: body for w, (k, body) in ONLY.items() if k == kind})
        cells += [(kind, src, ways) for src in SOURCES]

    try:
        for kind, src in {c[:2] for c in cells}:
            lib = os.path.join(work, "lib-%s-%s" % (kind, src))
            os.makedirs(os.path.join(lib, "src"))
            source = KINDS[kind][0] + spell(LIBRARY, kind)
            if src == "here":
                source = source.replace(SOA, "")
            elif src == "there":
                # (Only inside a function: the stub does not show it.)
                source = re.sub(r"(var (?:xs|shelf): \[\w+), layout: soa\](?! = \[\]\n)", r"\1]", source)
            libs[kind, src] = source
            with open(os.path.join(lib, "iron.toml"), "w") as f:
                f.write('[package]\nname = "wares"\nversion = "0.1.0"\ntype = "lib"\n')
            with open(os.path.join(lib, "src", "lib.iron"), "w") as f:
                f.write(source)
            rc, out = sh([iron, "build"] + flags, lib)
            if rc:
                print(out)
                sys.exit("FAIL: the library of %s does not build" % kind)

        def one(cell):
            kind, src, ways = cell
            name = "%s-%s" % (kind, src)
            here = os.path.join(work, name)
            os.makedirs(here)
            app = APP + "".join("func way_%s() {\n    println(\"== %s\")\n    %s\n    %s\n}\n"
                                % (way, way, SOURCES[src], body) for way, body in ways.items())
            if src == "there":
                app = app.replace(SOA, "")
            app = spell(app + "func main() {\n%s}\n" % "".join("    way_%s()\n" % w for w in ways), kind)
            target = os.path.join(work, "lib-%s-%s" % (kind, src), "target")
            with open(os.path.join(target, "wares.iron-stub")) as f:
                stub = f.read()
            if not stub.endswith("\n"):
                stub += "\n"
            texts = {
                "stub": '-- @file: "wares.iron-stub" @line: 1 @lines: %d\n%s-- @file: "app.iron" @line: 1\n%s'
                        % (stub.count("\n"), stub, app),
                "source": libs[kind, src] + "\n" + app,
                "rows": (libs[kind, src] + "\n" + app).replace(SOA, ""),
            }
            got = {}
            for how, text in texts.items():
                file = os.path.join(here, how + ".iron")
                with open(file, "w") as f:
                    f.write(text)
                cmd = [ironc, "build"] + flags
                cmd += ["--packed-source", file, "-L" + target, "-lwares"] if how == "stub" else [file]
                rc, out = sh(cmd + ["-o", how], here)
                if rc:
                    return "%s: the %s build fails\n%s" % (name, how, out[:1500])
                got[how] = sh([os.path.join(here, how)], here, 60)
            if got["rows"][0] != 0:
                return "%s: the list in rows ends with %s" % (name, got["rows"])
            for how in ("source", "stub"):
                if got[how] != got["rows"]:
                    want, have = (g[1].split("== ") for g in (got["rows"], got[how]))
                    wrong = [(w, h) for w, h in zip(want, have + [""] * len(want)) if w != h]
                    return "%s: the %s build ends with %d, %d ways differ from the list in rows, the first:\n" \
                           "want == %sgot == %s" % ((name, how, got[how][0], len(wrong)) + (wrong or [("", "")])[0])
            if grind:
                rc, out = sh([grind, "-q", "--error-exitcode=99", "--leak-check=full",
                              "--errors-for-leak-kinds=definite", os.path.join(here, "stub")], here)
                if rc:
                    return "%s: valgrind: %s" % (name, out[:1500])
            shutil.rmtree(here)
            return None

        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            failed = [r for r in pool.map(one, cells) if r]
    finally:
        shutil.rmtree(work, ignore_errors=True)
    for r in failed:
        print("FAIL " + r)
    print("library columns: %d programs, %d cells, %d failed"
          % (len(cells), sum(len(c[2]) for c in cells), len(failed)))
    if not failed and cells:
        print("library_columns OK")
    sys.exit(1 if failed or not cells else 0)


if __name__ == "__main__":
    main()
