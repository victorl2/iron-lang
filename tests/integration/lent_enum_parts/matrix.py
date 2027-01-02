#!/usr/bin/env python3
"""A value lent to a call has a part that is an enum with cells or an
interface value, and the call gives that part another value (#2974).

The keep of what the value owns pins the cells and the lists of the part.
The part released them under that pin and the program stopped, where an enum
or an interface value lent on its own is parked until the call returns. Now
the places of such parts are held beside the keep.

One program for each kind of part. In it every holder (how the value has the
part), every place the value is read from, every change and every reason the
value is kept for is a cell, chosen when it runs. Of every cell this asks:

  - the call reads the value as it was when it was lent;
  - the place has what the change gave it after the call;
  - the program ends with status 0, and valgrind finds no error and no leak.

The part with a `drop` block beside it is not held, and replacing that one
under the call stops the program as before (RESTS).

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--no-valgrind]
"""
import os
import re
import shutil
import signal
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''import os
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Res {
    var n: Int
    var s: String
    init(n: Int) {
        self.n = n
        self.s = name(n)
    }
    drop { ended += 1 }
}
var ended = 0
var change = 0
'''

TONE = '''interface Tone {
    readonly func label() -> String
    func rename(s: String)
}
object Plain impl Tone {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func label() -> String { return "plain {self.n}" }
    func rename(s: String) {}
}
'''

# The type of the part: its declaration, its name, what makes one that owns
# something, one that owns nothing, and the text of one.
KINDS = {
    "tree": ('''enum Tree { Leaf(Int), Fork(Tree, Tree) }
func text(t: Tree) -> String {
    match t {
        Tree.Leaf(i) -> { return "{i}" }
        Tree.Fork(l, r) -> { return "({text(l)} {text(r)})" }
    }
}
''', "Tree", "Tree.Fork(Tree.Leaf(K), Tree.Fork(Tree.Leaf(K + 1), Tree.Leaf(3)))", "Tree.Leaf(K)", "text(P)"),
    "named": ('''enum Word { End, Next(String, Word) }
func text(t: Word) -> String {
    match t {
        Word.End -> { return "." }
        Word.Next(s, w) -> { return "{s} {text(w)}" }
    }
}
''', "Word", "Word.Next(name(K), Word.Next(name(K + 1), Word.End))", "Word.End", "text(P)"),
    "list": ('''enum Bag { Items([Int]), Names([String]), None }
func text(t: Bag) -> String {
    match t {
        Bag.Items(l) -> { return "{l.len()} {l.sum()}" }
        Bag.Names(l) -> { return "{l.len()} {l[0]}" }
        Bag.None -> { return "none" }
    }
}
''', "Bag", "Bag.Names([name(K), name(K + 1)])", "Bag.None", "text(P)"),
    "map": ('''enum Table { Rows(Map[String, Int]), None }
func table(i: Int) -> Map[String, Int] {
    var m = Map[String, Int]()
    m.put(name(i), i)
    return m
}
func text(t: Table) -> String {
    match t {
        Table.Rows(m) -> { return "{m.len()} {m.has(name(1))}" }
        Table.None -> { return "none" }
    }
}
''', "Table", "Table.Rows(table(K))", "Table.None", "text(P)"),
    "small": (TONE + '''object Small impl Tone {
    var marks: [Int]
    init(i: Int) { self.marks = [i, i + 1] }
    readonly func label() -> String { return "small {self.marks.sum()}" }
    func rename(s: String) {}
}
''', "Tone", "Small(K)", "Plain(K)", "P.label()"),
    "large": (TONE + '''object Large impl Tone {
    var marks: [Int]
    var s: String
''' + "".join(f"    var w{k}: Int\n" for k in range(14)) + '''    init(i: Int) {
        self.marks = [i, i + 1]
        self.s = name(i)
''' + "".join(f"        self.w{k} = i + {k}\n" for k in range(14)) + '''    }
    readonly func label() -> String { return "large {self.marks.sum()} {self.s} {self.w13}" }
    func rename(s: String) { self.s = s }
}
''', "Tone", "Large(K)", "Plain(K)", "P.label()"),
    "treed": (TONE + '''enum Tree { Leaf(Int), Fork(Tree, Tree) }
func sum(t: Tree) -> Int {
    match t {
        Tree.Leaf(i) -> { return i }
        Tree.Fork(l, r) -> { return sum(l) + sum(r) }
    }
}
object Treed impl Tone {
    var t: Tree
    init(i: Int) { self.t = Tree.Fork(Tree.Leaf(i), Tree.Leaf(i + 1)) }
    readonly func label() -> String { return "treed {sum(self.t)}" }
    func rename(s: String) {}
}
''', "Tone", "Treed(K)", "Plain(K)", "P.label()"),
    # A payload, and an implementor, with a `drop` block: guarded as well.
    "ended": ('''enum Job { Runs(Res, Int), None }
func text(t: Job) -> String {
    match t {
        Job.Runs(r, i) -> { return "{r.n} {r.s} {i}" }
        Job.None -> { return "none" }
    }
}
''', "Job", "Job.Runs(Res(K), K)", "Job.None", "text(P)"),
    "dropper": (TONE + '''object Dropper impl Tone {
    var r: Res
    var s: String
    init(i: Int) {
        self.r = Res(i)
        self.s = name(i)
    }
    readonly func label() -> String { return "dropper {self.r.s} {self.s}" }
    func rename(s: String) { self.s = s }
}
''', "Tone", "Dropper(K)", "Plain(K)", "P.label()"),
    "ender": (TONE + '''object Ender impl Tone {
    var r: Res
    var marks: [Int]
    var s: String
    init(i: Int) {
        self.s = name(i)
        self.r = Res(i)
        self.marks = [i, i + 1]
    }
    readonly func label() -> String { return "ender {self.r.s} {self.s} {self.marks.sum()}" }
    func rename(s: String) { self.s = s }
}
''', "Tone", "Ender(K)", "Plain(K)", "P.label()"),
}

RENAMED = ("large", "ender", "dropper")
# How the value has the part: the type of the field, what makes it, and the
# part itself as a place of the value `X`.
HOLDERS = {
    "field": ("T", "MADE", "X.p", ""),
    "first": ("T", "MADE", "X.p", ""),      # (before the part with the `drop` block)
    "optional": ("T?", "MADE", "X.p", ""),
    "tuple": ("(Int, T)", "(1, MADE)", "X.p", ""),     # (replaced as a whole)
    "vector": ("[T; <=3]", "[BARE, MADE]", "X.p[1]", ""),
    "inside": ("In_inside", "In_inside(k)", "X.p.q",
               "object In_inside {\n    var q: T\n    init(k: Int) { self.q = MADE }\n}\n"),
}
# Where the value is: what is declared for it, and the value as a place. In
# `param` the call is made from a function that was given the value.
REACHES = {
    "global": ("var g_H = H(1)", "g_H"),
    "part": ("object Own_H {\n    var inner: H\n    init() { self.inner = H(1) }\n}\nvar g_H = Own_H()", "g_H.inner"),
    "list": ("var g_H: [H] = [H(8), H(1)]", "g_H[1]"),
    "columns": ("var g_H: [H, layout: soa] = [H(8), H(1)]", "g_H[1]"),
    "array": ("object Arr_H {\n    var xs: [H; 2]\n    init() { self.xs = [H(8), H(1)] }\n}\nvar g_H = Arr_H()", "g_H.xs[1]"),
    "shared": ("object Box_H {\n    var inner: H\n    init() { self.inner = H(1) }\n}\nvar g_H = shared Box_H()", "g_H.inner"),
    "param": ("var g_H = H(1)", "g_H"),
    "narrowed": ("var g_H = Opt_H()", "self.inner"),
    "loop": ("var g_H: [H] = [H(1)]", "g_H[0]"),
}
# `around`: the whole of what the value has the part in. `in place`: an
# implementor that keeps a text has it changed first.
# The part with the `drop` block is not held: after the other one was given
# another value it still stops the program, alone or with the whole value.
RESTS = ("field", "first")
CHANGES = ("bare", "same kind", "twice", "null", "around", "in place")
WAYS = ("callee", "function value", "later operand")


def part_text(holder, show, place):
    """The text of the part at `place`, as a statement that returns it."""
    if holder == "optional":
        return (f"val o = {place}\n    if o != null {{ return {show.replace('P', 'o')} }}\n    return \"null\""
                if show.startswith("text") else
                f"if {place} != null {{ return {show.replace('P', place)} }}\n    return \"null\"")
    if holder == "tuple":
        return f"val (_n, t) = {place}\n    return {show.replace('P', 't')}"
    return f"return {show.replace('P', place)}"


def program(kind):
    decl, ty, made, bare, show = KINDS[kind]
    src = HEAD + decl
    runs = []
    mk = lambda s, k: re.sub(r"\bK\b", k, s)
    for hn, (ft, init, part, extra) in HOLDERS.items():
        if hn == "tuple" and ty == "Tone":
            continue        # (an interface value is not taken out of one)
        put = (lambda v: f"(2, {v})") if hn == "tuple" else (lambda v: v)
        fill = lambda s: s.replace("MADE", mk(made, "k")).replace("BARE", mk(bare, "k"))
        src += re.sub(r"\bT\b", ty, fill(extra))
        # With a part that has a `drop` block the value is kept by what it
        # owns whatever the kind of the part is.
        fields = ["    var d: Res\n", "    var p: " + re.sub(r"\bT\b", ty, ft) + "\n"]
        fields = "".join(fields[::-1] if hn == "first" else fields)
        src += f'''object {hn}_v {{
{fields}    init(k: Int) {{
        self.d = Res(k)
        self.p = {fill(init)}
    }}
}}
func show_{hn}(x: {hn}_v) -> String {{
    {part_text(hn, show, part.replace("X", "x"))}
}}
'''
        for rn, (decls, place) in REACHES.items():
            tag = f"{hn}_{rn}"
            src += re.sub(r"\bH\b", f"{hn}_v", decls.replace("_H", f"_{tag}")) + "\n"
            place = place.replace("_H", f"_{tag}")
            at = part.replace("X", place)
            again = re.sub(r"\bk\b", "9", fill(init))
            null = f"{at} = null" if hn == "optional" else f"{at} = {put(mk(bare, '4'))}"
            set_ = f'''    if change == 0 {{ {at} = {put(mk(bare, "5"))} }}
    if change == 1 {{ {at} = {put(mk(made, "6"))} }}
    if change == 2 {{
        {at} = {put(mk(made, "6"))}
        {at} = {put(mk(bare, "7"))}
    }}
    if change == 3 {{ {null} }}
    if change == 4 {{ {place}.p = {again} }}
'''
            if kind in RENAMED:
                named = f"{at}.rename(name(40))"
                if hn == "optional":    # (not seen as narrowed here)
                    named = ""
                set_ += f"    if change == 5 {{\n        {named}\n        {at} = {mk(bare, '5')}\n    }}\n"
            owner = ""
            if rn == "narrowed":
                # (Only methods of the object see the field as narrowed, and
                # a test ends where anything runs code.)
                src += f"func alter_{tag}(var x: {hn}_v) {{\n{set_.replace(place, 'x')}}}\n"
                owner = f"    func set() {{\n    if {place} != null {{ alter_{tag}({place}) }}\n    }}\n"
                set_ = f"    g_{tag}.set()\n"
            src += f'''func set_{tag}() {{
{set_}}}
func later_{tag}() -> Int {{
    set_{tag}()
    return 1
}}
func use0_{tag}(x: {hn}_v) -> String {{
    set_{tag}()
    return "{{x.d.n}} {{show_{hn}(x)}}"
}}
func use1_{tag}(x: {hn}_v, f: func() -> Void) -> String {{
    f()
    return "{{x.d.n}} {{show_{hn}(x)}}"
}}
func use2_{tag}(x: {hn}_v, n: Int) -> String {{ return "{{x.d.n}} {{show_{hn}(x)}}" }}
'''
            calls = lambda x: f'''    if way == 0 {{ println("read {{use0_{tag}({x})}}") }}
    if way == 1 {{ println("read {{use1_{tag}({x}, func() {{ set_{tag}() }})}}") }}
    if way == 2 {{ println("read {{use2_{tag}({x}, later_{tag}())}}") }}
'''
            now = f'    println("is {{show_{hn}({place})}}")\n'
            if rn == "param":
                src += f"func go_{tag}(var x: {hn}_v, way: Int) {{\n{calls('x')}}}\n"
                body = f"    go_{tag}({place}, way)\n"
            elif rn == "narrowed":
                body = f"    g_{tag}.go(way)\n"
                src += (f"object Opt_{tag} {{\n    var inner: {hn}_v?\n    init() {{ self.inner = {hn}_v(1) }}\n{owner}"
                        f"    func go(way: Int) {{\n    if {place} != null {{\n{calls(place).splitlines(True)[0]}    }}\n    }}\n"
                        f"    func show() {{\n    if {place} != null {{\n{now}    }}\n    }}\n"
                        f"    func first() {{\n    if {place} != null {{\n{now.replace('is ', 'was ')}    }}\n    }}\n}}\n")
            elif rn == "loop":
                body = f"    for x in g_{tag} {{\n{calls('x')}    }}\n"
            else:
                body = calls(place)
            fresh = re.search(r"^var g_\w+(?:: [^=]+)? = (.*)$", re.sub(r"\bH\b", f"{hn}_v", decls.replace("_H", f"_{tag}")), re.M).group(1)
            was = now.replace("is ", "was ")
            if rn == "narrowed":
                was, now = f"    g_{tag}.first()\n", f"    g_{tag}.show()\n"
            src += f'''func cell_{tag}(way: Int) {{
    g_{tag} = {fresh}
{was}{body}{now}}}
'''
            runs.append((hn, rn, f"cell_{tag}"))
        if hn in RESTS:
            at = part.replace("X", f"g_{hn}_global")
            src += f'''func rest_{hn}(x: {hn}_v, whole: Bool) -> Int {{
    {at} = {mk(bare, "5")}
    println("part")
    if whole {{ g_{hn}_global = {hn}_v(9) }} else {{ g_{hn}_global.d = Res(9) }}
    println("rest")
    return x.d.n
}}
'''
    src += "func main() {\n    val only = OS.env(\"CELL\")\n    for w in range(3) {\n        for c in range(6) {\n            change = c\n"
    for n, (_, _, f) in enumerate(runs):
        src += f'''            if only == null or only == "{n} {{c}} {{w}}" {{
                println("cell {n} {{c}} {{w}}")
                {f}(w)
            }}
'''
    src += "        }\n    }\n"
    for hn in RESTS:
        for w in ("false", "true"):
            src += f'''    if only != null and only == "rest {hn} {w}" {{ println("read {{rest_{hn}(g_{hn}_global, {w})}}") }}
'''
    src += "}\n"
    return src, runs


def sh(cmd, limit, env=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=limit, errors="replace", env=env)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return 124, "", "TIMEOUT"


def build(ironc, work, kind):
    path = os.path.join(work, kind + ".iron")
    src, runs = program(kind)
    with open(path, "w") as f:
        f.write(src)
    exe = os.path.join(work, kind + ".bin")
    rc, out, err = sh([ironc, "build", "--borrow-check=off", path, "-o", exe], 600)
    return kind, runs, exe, "" if rc == 0 else f"{kind}: does not build: {(out + err)[-2500:]}"


def judge(kind, runs, cells, rc, out, err):
    parts = re.split(r"^cell (\d+) (\d) (\d)$", out, flags=re.M)[1:]
    got = {(int(parts[k]), int(parts[k + 1]), int(parts[k + 2])): parts[k + 3] for k in range(0, len(parts), 4)}
    bad = []
    for n, c, w in cells:
        what = f"{kind} {runs[n][0]} {runs[n][1]}: {CHANGES[c]}, {WAYS[w]}"
        text = got.get((n, c, w))
        if text is None:
            bad.append(f"{what}: did not run")
            continue
        was, read, now = (re.findall(rf"^{k} (.*)$", text, re.M) for k in ("was", "read", "is"))
        if len(was) != 1 or len(read) != 1 or len(now) != 1:
            bad.append(f"{what}: stopped:\n{text}{err[:300]}")
        elif read[0] != f"1 {was[0]}":
            bad.append(f"{what}: the call read {read[0]}, lent {was[0]}")
        elif now[0] == was[0]:
            bad.append(f"{what}: the place still has {now[0]}")
    if rc != 0:
        bad.append(f"{kind}: ended with {rc}: {err[:900]}")
    return bad


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, only, vg = 4, "", shutil.which("valgrind") is not None
    i = 2
    while i < len(args):
        if args[i] == "-j":
            jobs = int(args[i + 1]); i += 2
        elif args[i] == "--only":
            only = args[i + 1]; i += 2
        elif args[i] == "--no-valgrind":
            vg = False; i += 1
        else:
            print(f"unknown argument {args[i]}")
            return 2
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    kinds = [k for k in KINDS if only in k]
    bad, done, wrong = [], 0, 0
    env = {k: v for k, v in os.environ.items() if k != "CELL"}
    cmd = ["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
           "--errors-for-leak-kinds=definite"] if vg else []
    with ThreadPoolExecutor(jobs) as pool:
        ready = list(pool.map(lambda k: build(ironc, work, k), kinds))
        whole = list(pool.map(lambda r: None if r[3] else sh(cmd + [r[2]], 600, env), ready))
        for (kind, runs, exe, err), ran in zip(ready, whole):
            if err:
                bad.append(err)
                continue
            # (a narrowed field is refused beside anything else that runs code)
            cells = [(n, c, w) for n in range(len(runs)) for c in range(len(CHANGES)) for w in range(len(WAYS))
                     if (runs[n][1] != "narrowed" or w == 0) and (c != 5 or kind in RENAMED and runs[n][0] != "optional")]
            done += len(cells) + 2 * len(RESTS)
            rests = [f"rest {h} {w}" for h in RESTS for w in ("false", "true")]
            for what, (rc, out, err) in zip(rests, pool.map(lambda c: sh([exe], 60, dict(env, CELL=c)), rests)):
                if rc != -signal.SIGABRT or out != "part\n" or "a part of a value that is in use was released" not in err:
                    wrong += 1
                    bad.append(f"{kind} {what}: ended with {rc}, not with a stop at the guarded part:\n{out}{err[:300]}")
            errs = judge(kind, runs, cells, *ran)
            if not errs:
                continue
            # A stop hides the cells after it: each is run on its own.
            alone = list(pool.map(lambda cell: judge(kind, runs, [cell], *sh(
                [exe], 60, dict(env, CELL=" ".join(map(str, cell))))), cells))
            failed = [e[0] for e in alone if e]
            wrong += len(failed)
            bad += failed or errs[-1:]
    if "--list" in os.environ.get("LENT_ENUM_PARTS", ""):
        print("\n".join(b.splitlines()[0] for b in bad))
    for b in bad[:20]:
        print(b)
    if bad or not done:
        print(f"lent_enum_parts_matrix FAILED: {wrong} of {done} cells in {len(kinds)} programs")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print(f"lent_enum_parts_matrix OK: {done} cells in {len(kinds)} programs" + ("" if vg else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
