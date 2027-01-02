#!/usr/bin/env python3
"""The round of a `for` loop over a view reads an element whose part was
changed where it is and then replaced (#2774).

The round holds each interface value of its element by the address the view
has it at. A view pins nothing, so what is released there waits for the end
of the round only when it is known for the value the round read: by all that
it owns, or, when a field of it was assigned since, by what it still owns of
that. Not known, its list was freed under the round and the program stopped.

One program for each kind of value and place of it in the element; which change, which replacement, whether the round reads its variable
afterwards and whether the loop is the one over the view or the one over the
array itself are chosen when it runs. Of every cell this asks:

  - it ends with status 0 and prints the same with both loops;
  - what the round reads after the change is what the element was when the
    round started;
  - valgrind finds no memory error and no leak.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--no-valgrind]
"""
import itertools
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''import os
func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape {
    readonly func label() -> String
    func rename(s: String)
    func count(k: Int)
}
enum Bag { Items([Int]), Named(String), None }
object Circle impl Shape {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func label() -> String { return self.tag }
    func rename(s: String) { self.tag = s }
    func count(k: Int) {}
}
'''

# The fields of the value besides its tag and its number, what sets them,
# and what reads them.
OWNS = {
    "ints": ("var marks: [Int]", "self.marks = [i, i + 1]", "{self.marks.sum()}"),
    "names": ("var items: [String]", "self.items = [name(i + 1), name(i + 2)]", "{self.items[1]}"),
    "map": ("var m: Map[String, Int]", 'self.m = Map[String, Int]()\n        self.m.put(name(i), i)',
            "{self.m.len()}"),
    "set": ("var m: Set[String]", 'self.m = Set[String]()\n        self.m.add(name(i))', "{self.m.len()}"),
    "rows": ("var rows: [[Int]; <=3]", "self.rows = [[i], [i, i + 1]]", "{self.rows[1].sum()}"),
    "bag": ("var bag: Bag", "self.bag = Bag.Items([i, i + 1])", "{bagged(self.bag)}"),
    "inner": ("var inner: Tone", "self.inner = Leaf(i)", "{self.inner.label()}"),
    "optlist": ("var marks: [Int]?", "self.marks = [i, i + 1]", "{total(self.marks)}"),
    "cell": ("var marks: [Int]\n" + "\n".join(f"    var w{k}: Int" for k in range(14)),
             "self.marks = [i, i + 1]\n" + "\n".join(f"        self.w{k} = i" for k in range(14)),
             "{self.marks.sum()} {self.w13}"),
}
EXTRA = {
    "bag": '''func bagged(b: Bag) -> Int {
    match b {
        Bag.Items(l) -> { return l.sum() }
        Bag.Named(s) -> { return s.len() }
        Bag.None -> { return 0 }
    }
}
''',
    "inner": '''interface Tone { readonly func label() -> String }
object Leaf impl Tone {
    var tag: String
    var marks: [Int]
    init(i: Int) {
        self.tag = name(i + 3)
        self.marks = [i, i + 1]
    }
    readonly func label() -> String { return "{self.tag} {self.marks.sum()}" }
}
''',
    "optlist": '''func total(l: [Int]?) -> Int {
    if l != null { return l.sum() }
    return 0
}
''',
}
FORMS = {"header": "", "bound": "val v = self.xs.view()\n            ", "slice": ""}
OVER = {"header": "self.xs.view()", "bound": "v", "slice": "self.xs.view().slice(0, two())"}
# Where the element has the value: a field, an optional one, one place of a
# bounded vector. (A view of a bounded vector, and one of an array whose
# elements are interface values, is refused in every build when its elements
# may be replaced.)
HOLDERS = ("field", "optional", "vector")

CHANGES = ("none", "tag", "number", "tag twice", "both")
REPLACES = ("other kind", "same kind", "twice", "whole element", "null")
CELLS = tuple(itertools.product(range(len(CHANGES)), range(len(REPLACES)), range(2)))


def program(own, form, holder):
    field, init, read = OWNS[own]
    src = HEAD + EXTRA.get(own, "")
    src += f'''object Poly impl Shape {{
    var tag: String
    var n: Int
    {field}
    init(i: Int) {{
        self.tag = name(i)
        self.n = i
        {init}
    }}
    readonly func label() -> String {{ return "{{self.tag}} {{self.n}} {read}" }}
    func rename(s: String) {{ self.tag = s }}
    func count(k: Int) {{ self.n = k }}
}}
'''
    t, place, var, made = {"field": ("Shape", "store.xs[i].a", "s.a", "Poly(i)"),
                           "optional": ("Shape?", "store.xs[i].a", "s.a", "Poly(i)"),
                           "vector": ("[Shape; <=3]", "store.xs[i].a[1]", "s.a[1]", "[Circle(i + 5), Poly(i)]")}[holder]
    methods = "" if holder != "optional" else '''    func rename(s: String) { if self.a != null { self.a.rename(s) } }
    func count(k: Int) { if self.a != null { self.a.count(k) } }
    readonly func label() -> String {
        if self.a != null { return self.a.label() }
        return "null"
    }
'''
    src += f'''object Holder {{
    var n: Int
    var a: {t}
    init(i: Int) {{
        self.n = i
        self.a = {made}
    }}
{methods}}}
'''
    # The optional part is read and changed by methods of its holder.
    reach = (lambda pl: pl[:-2]) if holder == "optional" else (lambda pl: pl)
    show = lambda word, pl: f'println("{word} {{{reach(pl)}.label()}}")'
    ren = lambda k: f"{reach(place)}.rename(name({k}))"
    cnt = lambda k: f"{reach(place)}.count({k})"
    null = f"{place} = null" if holder == "optional" else f"{place} = Circle(70)"
    if form == "slice":
        src += "func two() -> Int { return 2 }\n"
    src += f'''object Store {{
    var xs: [Holder; 2]
    var change: func(Int, Int) -> Void
    var replace: func(Int, Int) -> Void
    init() {{
        self.xs = [Holder(0), Holder(10)]
        self.change = func(i: Int, c: Int) {{}}
        self.replace = func(i: Int, r: Int) {{}}
    }}
    func run(plain: Bool, c: Int, r: Int, reads: Int) {{
        var i = 0
        if plain {{
            for s in self.xs {{
                self.change(i, c)
                self.replace(i, r)
                if reads == 1 {{ {show("read", var)} }}
                i += 1
            }}
        }} else {{
            {FORMS[form]}for s in {OVER[form]} {{
                self.change(i, c)
                self.replace(i, r)
                if reads == 1 {{ {show("read", var)} }}
                i += 1
            }}
        }}
    }}
}}
var store = Store()
func change(i: Int, c: Int) {{
    if c == 1 or c == 3 or c == 4 {{ {ren("50 + i")} }}
    if c == 2 or c == 4 {{ {cnt("90 + i")} }}
    if c == 3 {{ {ren("55 + i")} }}
}}
func replace(i: Int, r: Int) {{
    if r == 0 or r == 2 {{ {place} = Circle(60 + i) }}
    if r == 1 {{ {place} = Poly(60 + i) }}
    if r == 2 {{
        {ren("65 + i")}
        {place} = Poly(67 + i)
    }}
    if r == 3 {{ store.xs[i] = Holder(80 + i) }}
    if r == 4 {{ {null} }}
}}
func cell(c: Int, r: Int, reads: Int, plain: Bool) {{
    println("cell {{c}} {{r}} {{reads}} {{plain}}")
    store.xs = [Holder(0), Holder(10)]
    for i in range(2) {{ {show("was", place)} }}
    store.run(plain, c, r, reads)
    for i in range(2) {{ {show("is", place)} }}
}}
func main() {{
    store.change = change
    store.replace = replace
    val only = OS.env("CELL")
    for c in range(5) {{
        for r in range(5) {{
            for reads in range(2) {{
                if only != null and only != "{{c}}{{r}}{{reads}}" {{ continue }}
                cell(c, r, reads, false)
                cell(c, r, reads, true)
            }}
        }}
    }}
}}
'''
    return src


def sh(cmd, limit, env=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=limit, errors="replace", env=env)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return 124, "", "TIMEOUT"


def build(ironc, work, p):
    tag = "-".join(p)
    path = os.path.join(work, tag + ".iron")
    with open(path, "w") as f:
        f.write(program(*p))
    exe = os.path.join(work, tag + ".bin")
    rc, out, err = sh([ironc, "build", "--borrow-check=off", path, "-o", exe], 300)
    return p, exe, "" if rc == 0 else f"{tag}: does not build: {(out + err)[-1500:]}"


def judge(tag, cells, rc, out, err):
    """What is wrong in one run over `cells`, by cell."""
    parts = re.split(r"^cell (\d) (\d) (\d) (true|false)$", out, flags=re.M)[1:]
    got = {tuple(parts[k:k + 4]): parts[k + 4] for k in range(0, len(parts), 5)}
    bad = []
    for c, r, reads in cells:
        what = f"{tag}: change {CHANGES[c]}, replace {REPLACES[r]}, reads {reads}"
        view, plain = (got.get((str(c), str(r), str(reads), p), "") for p in ("false", "true"))
        was = re.findall(r"^was (.*)$", view, re.M)
        read = re.findall(r"^read (.*)$", view, re.M)
        if view != plain:
            bad.append(f"{what}: the loops differ:\n{view}--\n{plain}")
        elif len(was) != 2 or read != (was if reads else []):
            bad.append(f"{what}: the round did not read the element it was given:\n{view}")
    if rc != 0:
        bad.append(f"{tag}: ended with {rc}: {err[:600]}")
    return bad


def check(job):
    p, exe, vg = job
    tag, cells = "-".join(p), list(CELLS)
    env = {k: v for k, v in os.environ.items() if k != "CELL"}
    cmd = ["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
           "--errors-for-leak-kinds=definite", exe] if vg else [exe]
    bad = judge(tag, cells, *sh(cmd, 300, env))
    if not bad:
        return 0, []
    # A stop hides the cells after it: each is run on its own.
    alone = []
    for cell in cells:
        alone += judge(tag + " " + "".join(map(str, cell)), [cell],
                       *sh([exe], 60, dict(env, CELL="".join(map(str, cell))))) and [cell]
    return len(alone), bad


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
    # The way the view is named in turn: it does not change what is released.
    forms = list(FORMS)
    programs = [(own, forms[(n + m) % 3], holder)
                for n, own in enumerate(OWNS) for m, holder in enumerate(HOLDERS)]
    programs = [p for p in programs if only in "-".join(p)]
    bad, done, stopped = [], 0, 0
    with ThreadPoolExecutor(jobs) as pool:
        ready = []
        for p, exe, err in pool.map(lambda p: build(ironc, work, p), programs):
            if err:
                bad.append(err)
            else:
                ready.append((p, exe, vg))
        for alone, errs in pool.map(check, ready):
            done += len(CELLS)
            stopped += alone
            bad += errs[-1:]
    for b in bad[:20]:
        print(b)
    if bad or not done:
        print(f"for_view_changed_matrix FAILED: {stopped} of {done} cells in {len(programs)} programs")
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print(f"for_view_changed_matrix OK: {done} cells in {len(programs)} programs"
          + ("" if vg else ", without valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
