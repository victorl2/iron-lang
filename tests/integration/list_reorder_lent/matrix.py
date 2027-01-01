#!/usr/bin/env python3
"""reverse(), sort() and sort_by() of a list or an array while a call has one
of its elements where it is (#3153, #3160).

An element given to a `var` parameter, to a pointer parameter or to a method
that changes it is given by its address. A reverse and a sort leave the
buffer where it is and put another element at that address, and the call
went on with that one: accepted in every mode, nothing for valgrind to see.
Such a call now pins its element, and all three stop while it runs. Nothing else
that reads the list pins it so: a loop, a call given the value, a call that
has returned and an element of another list go on.

Every program is accepted without the checker and built twice, as one
program and with the functions that lend (LIB) in a library of its own. One
program holds the uses and the changes of a list and a place, and each is a
run of its own (CELL).

  KINDS    what is reordered, three elements: a list of objects, in rows and in columns, of
           numbers and of strings; arrays of fixed size; bounded vectors;
           and each of the three with handles as elements, which go on (the
           call has the object).
  USES     what is using the element.
  PLACES   where the list is kept.
  BUILTIN  a built-in method that reads a list or a map that is an element.

A run that goes on prints what the model computes, one that must stop
prints "before" and stops with the message of its kind.

usage: matrix.py IRONC [--jobs N] [--only SUBSTRING] [--no-valgrind]
"""
import argparse
import concurrent.futures
import os
import resource
import shutil
import subprocess
import sys
import tempfile

LIST_STOP = "list changed while a pointer to one of its elements is in use"
ARRAY_STOP = "array reversed or sorted while a call that uses one of its elements is running"
VECTOR_STOP = "an element moved in its bounded vector while a call that uses it is running"

BASE = """
pub object P {
    pub var tag: String
    pub var n: Int
    pub init(tag: String) {
        self.tag = tag
        self.n = 0
    }
    pub func mark_after(f: func() -> Void) {
        f()
        self.tag = self.tag + "!"
    }
    pub func mark_by(n: Int) { if n > 0 { self.tag = self.tag + "!" } }
}
pub object Holder {
    pub var p: P
    pub init(tag: String) { self.p = P(tag) }
    pub func mark_after(f: func() -> Void) { self.p.mark_after(f) }
    pub func mark_by(n: Int) { self.p.mark_by(n) }
}
pub func count(f: func() -> Void) -> Int {
    f()
    return 1
}
pub func mark_text(var s: String, f: func() -> Void) {
    f()
    s = s + "!"
}
"""
# For each element type T (named N), what lends one.
ELEM = """
pub func change_N(var e: T, f: func() -> Void) {
    f()
    MARK
}
pub func task_N(var e: T, f: func() -> Void) {
    val t = spawn("turn") { f() }
    await t
    MARK
}
pub func pass_N(var e: T, f: func() -> Void) { change_N(e, f) }
pub func change_by_N(var e: T, n: Int) { if n > 0 { MARK } }
pub func show_N(e: *T, f: func() -> Void) {
    f()
    println("saw {TEXT}")
}
pub func show_opt_N(e: ?*T, f: func() -> Void) {
    f()
    if e != null { println("saw {TEXT}") }
}
pub func show_by_N(e: *T, n: Int) { if n > 0 { println("saw {TEXT}") } }
pub func value_N(e: T, f: func() -> Void) {
    f()
    println("saw {TEXT}")
}
"""
# For each list type L (named K) of elements N.
LIST = """
pub func var_K(var xs: L, f: func() -> Void) { change_N(xs[0], f) }
pub func pass_K(var xs: L, f: func() -> Void) { pass_N(xs[0], f) }
pub func task_K(var xs: L, f: func() -> Void) { task_N(xs[0], f) }
pub func pointer_K(var xs: L, f: func() -> Void) { show_N(xs[0], f) }
pub func opt_pointer_K(var xs: L, f: func() -> Void) { show_opt_N(xs[0], f) }
pub func later_K(var xs: L, f: func() -> Void) { change_by_N(xs[0], count(f)) }
pub func later_pointer_K(var xs: L, f: func() -> Void) { show_by_N(xs[0], count(f)) }
pub func in_loop_K(var xs: L, f: func() -> Void) {
    for x in xs {
        change_N(xs[0], f)
        if x == x { break }
    }
}
pub func value_K(var xs: L, f: func() -> Void) { value_N(xs[0], f) }
pub func loop_K(var xs: L, f: func() -> Void) {
    var i = 0
    for e in xs {
        if i == 0 {
            f()
            println("saw {TEXT}")
        }
        i += 1
    }
}
pub func ended_K(var xs: L, f: func() -> Void) {
    change_by_N(xs[0], 1)
    f()
}
pub func middle_K(var xs: L, f: func() -> Void) { change_N(xs[1], f) }
pub func later_middle_K(var xs: L, f: func() -> Void) { change_by_N(xs[1], count(f)) }
"""
OBJECTS = """
pub func receiver_K(var xs: L, f: func() -> Void) { xs[0].mark_after(f) }
pub func later_receiver_K(var xs: L, f: func() -> Void) { xs[0].mark_by(count(f)) }
pub func part_K(var xs: L, f: func() -> Void) { mark_text(xs[0].tag, f) }
"""
# Elements that are handles: the call has the object behind the handle,
# and the handle may go anywhere in the list.
HANDLES = """
pub func receiver_K(var xs: L, f: func() -> Void) { xs[0].mark_after(f) }
pub func later_receiver_K(var xs: L, f: func() -> Void) { xs[0].mark_by(count(f)) }
pub func part_K(var xs: L, f: func() -> Void) { change_p(xs[0].p, f) }
pub func later_part_K(var xs: L, f: func() -> Void) { change_by_p(xs[0].p, count(f)) }
pub func later_pointer_K(var xs: L, f: func() -> Void) { show_by_p(xs[0].p, count(f)) }
"""
ELEMS = {"p": ("P", 'e.tag = e.tag + "!"', "e.tag"), "i": ("Int", "e += 100", "e"), "s": ("String", 'e = e + "!"', "e")}
# name -> (element, list type, declared type, initial value, stop)
OBJ = '[P("c"), P("a"), P("b")]'
HOLDERS = '[shared Holder("c"), shared Holder("a"), shared Holder("b")]'
KINDS = {
    "rows": ("p", "[P]", "[P]", OBJ, LIST_STOP),
    "columns": ("p", "[P]", "[P, layout: soa]", OBJ, LIST_STOP),
    "numbers": ("i", "[Int]", "[Int]", "[3, 1, 2]", LIST_STOP),
    "strings": ("s", "[String]", "[String]", '["c", "a", "b"]', LIST_STOP),
    "fixed": ("p", "[P; 3]", "[P; 3]", OBJ, ARRAY_STOP),
    "fixed_numbers": ("i", "[Int; 3]", "[Int; 3]", "[3, 1, 2]", ARRAY_STOP),
    "bounded": ("p", "[P; <=3]", "[P; <=3]", OBJ, VECTOR_STOP),
    "bounded_numbers": ("i", "[Int; <=4]", "[Int; <=4]", "[3, 1, 2]", VECTOR_STOP),
    "bounded_strings": ("s", "[String; <=4]", "[String; <=4]", '["c", "a", "b"]', VECTOR_STOP),
    "handles": ("h", "[shared Holder]", "[shared Holder]", HOLDERS, None),
    "fixed_handles": ("h", "[shared Holder; 3]", "[shared Holder; 3]", HOLDERS, None),
    "bounded_handles": ("h", "[shared Holder; <=3]", "[shared Holder; <=3]", HOLDERS, None),
}
LENT = ("var", "pass", "task", "pointer", "opt_pointer", "later", "later_pointer", "in_loop", "receiver",
        "later_receiver", "part", "later_part", "middle", "later_middle")
READS = ("pointer", "opt_pointer", "later_pointer", "value", "loop")
USES = LENT + ("value", "loop", "ended")
# The key of a sort_by, for each kind of element: the order of a sort.
KEYS = {
    "p": "func(v: P) -> String { return v.tag }",
    "i": "func(v: Int) -> Int { return v }",
    "s": "func(v: String) -> String { return v }",
    "h": "func(v: shared Holder) -> String { return v.p.tag }",
}
PLACES = {
    "global": ("var xs: %(decl)s = %(make)s", "", "xs"),
    "field": ("object Book {\n    var xs: %(decl)s\n    init() { self.xs = %(make)s }\n}\nvar b: Book = Book()", "", "b.xs"),
    "handle": ("object Book {\n    var xs: %(decl)s\n    init() { self.xs = %(make)s }\n}\n"
               "var b: shared Book = shared Book()", "", "b.xs"),
    "element": ("object Book {\n    var xs: %(decl)s\n    init() { self.xs = %(make)s }\n}\n"
                "var bs: [Book] = [Book(), Book()]", "", "bs[0].xs"),
    "captured": (None, "", "xs"),
}

# A built-in method of a list or a map that is an element, which only reads:
# the receiver is where it is while the operands run. name -> (call, what it
# prints when another list is reversed, and the message of the stop).
BUILTIN = {
    "list_contains": ("ls[0].contains(NUM)", "true", LIST_STOP),
    "list_get": ("ls[0].get(NUM - 1)", "1", LIST_STOP),
    "map_has": ("ms[0].has(KEY)", "true", LIST_STOP),
    "map_get": ("ms[0].get_or(KEY, 0)", "1", LIST_STOP),
    "array_contains": ("al[0].contains(NUM)", "true", ARRAY_STOP),
    "vector_contains": ("bl[0].contains(NUM)", "true", VECTOR_STOP),
}
BUILTIN_HEAD = """import os
import map
var ls: [[Int]] = [[1], [2, 3]]
var al: [[Int]; 2] = [[1], [2, 3]]
var bl: [[Int]; <=3] = [[1], [2, 3]]
var ms: [Map[String, Int]] = []
var other: [[Int]] = [[1], [2, 3]]
func turn(all: Bool) {
    if all {
        ls.reverse()
        al.reverse()
        bl.reverse()
        ms.reverse()
    } else { other.reverse() }
}
func num(all: Bool) -> Int {
    turn(all)
    return 1
}
func key(all: Bool) -> String {
    turn(all)
    return "a"
}
func main() {
    val cell = OS.env_or("CELL", "")
    var m: Map[String, Int] = Map[String, Int]()
    m.put("a", 1)
    ms.push(m.copy())
    ms.push(Map[String, Int]())
    println("before")
"""


def builtin_program():
    out = [BUILTIN_HEAD]
    for name, (call, _, _) in BUILTIN.items():
        for change in ("same", "other"):
            text = call
            for word, fn in (("NUM", "num"), ("KEY", "key")):
                text = text.replace(word, "%s(%s)" % (fn, "true" if change == "same" else "false"))
            out.append('    if cell == "%s_%s" { println("{%s}") }\n' % (name, change, text))
    return "".join(out) + "}\n"


def lib_text():
    out = [BASE]
    for n, (t, mark, text) in ELEMS.items():
        out.append(ELEM.replace("_N", "_" + n).replace("T,", t + ",").replace("*T", "*" + t)
                   .replace("MARK", mark).replace("{TEXT}", "{%s}" % text))
    for k, (n, lt, decl, _, _) in KINDS.items():
        if k == "columns":
            continue            # the list of rows is given in either layout
        text = HANDLES if n == "h" else LIST + (OBJECTS if n == "p" else "")
        if n != "h":
            text = text.replace("{TEXT}", "{%s}" % ELEMS[n][2])
        if n == "p":
            text = text.replace("x == x", "x.n == 0")
        out.append(text.replace("_K", "_" + k).replace("_N", "_" + n).replace("xs: L", "xs: " + lt))
    return "".join(out)


def model(kind, use, change):
    """What the program prints after "before", or None where it stops."""
    n, _, _, _, stop = KINDS[kind]
    vals = [3, 1, 2] if n == "i" else ["c", "a", "b"]
    xs = [[v] for v in vals]
    moves = change != "other"
    if stop and moves and use in LENT and not (use.endswith("middle") and change == "reverse"):
        return None
    at = 1 if use.endswith("middle") else 0
    lent = xs[at]           # the value of the element, wherever it goes
    if change == "reverse":
        xs.reverse()
    elif change in ("sort", "sort_by"):
        xs.sort()
    out = []
    if use in READS:
        out.append("saw %s" % lent[0])
    else:
        lent[0] += 100 if n == "i" else "!"
    out.append(" ".join(str(x[0]) for x in xs))
    return "\n".join(out) + "\n"


def program(kind, place, jobs):
    """One program for a list of a kind in a place: CELL in the environment
    says which use and which change it makes."""
    n, _, decl, make, _ = KINDS[kind]
    head, _, at = PLACES[place]
    text = {"p": "%s[%d].tag", "h": "%s[%d].p.tag"}.get(n, "%s[%d]")
    show = '    println("%s")\n' % " ".join("{" + text % (at, i) + "}" for i in range(3))
    changes = sorted({c for _, _, c, _, _ in jobs})
    out = ["import os\n", "var other: %s = %s\n" % (decl, make)]

    def act(c):
        if c == "other":
            return "other.reverse()"
        return "%s.%s(%s)" % (at, c, KEYS[n] if c == "sort_by" else "")
    if place != "captured":
        out.append(head % {"decl": decl, "make": make} + "\n")
        out += ["func f_%s() { %s }\n" % (c, act(c)) for c in changes]
    out.append('func main() {\n    val cell = OS.env_or("CELL", "")\n')
    if place == "captured":
        out.append("    var xs: %s = %s\n" % (decl, make))
    out.append('    println("before")\n')
    for _, u, c, _, _ in jobs:
        f = "func() -> Void { %s }" % act(c) if place == "captured" else "f_" + c
        out.append('    if cell == "%s_%s" { %s_%s(%s, %s) }\n'
                   % (u, c, u, "rows" if kind == "columns" else kind, at, f))
    return "".join(out) + show + "}\n"


def no_core():
    """A stop aborts. Handing each core to a handler of the machine takes
    longer than the run; the limit 1 (0 does not) turns the handler off."""
    try:
        resource.setrlimit(resource.RLIMIT_CORE, (1, 1))
    except (ValueError, OSError):
        pass


def one_source(lib):
    return "\n".join(l.replace("    pub ", "    ", 1) if l.startswith("    pub ") else
                     l[4:] if l.startswith("pub ") else l for l in lib.split("\n"))


def cells():
    for k, (n, _, _, _, stop) in KINDS.items():
        growable = stop == LIST_STOP or k == "handles"
        for u in USES:
            if n == "h":
                if u not in ("receiver", "later_receiver", "part", "later_part", "later_pointer"):
                    continue
            elif u == "later_part" or (n != "p" and u in ("receiver", "later_receiver", "part")):
                continue
            for c in ("reverse", "sort", "sort_by", "other"):
                if c == "sort" and n not in ("i", "s"):
                    continue
                # (An array and a bounded vector have no sort_by.)
                if c == "sort_by" and not growable:
                    continue
                for p in PLACES:
                    # What the other places decide is where the list is,
                    # not what is done to it.
                    if p != "global" and c == "other":
                        continue
                    # (A closure over a variable is not given to a task.)
                    if u == "task" and p == "captured":
                        continue
                    for b in ("one", "lib"):
                        # (A library reads a list kept in columns as rows, #3117.)
                        if b == "lib" and (p not in ("global", "element") or k == "columns"):
                            continue
                        yield k, u, c, p, b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--only", default="")
    ap.add_argument("--no-valgrind", action="store_true")
    ap.add_argument("--build-flag", action="append", default=[], help="given to every build (--release)")
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    iron = os.path.join(os.path.dirname(ironc), "iron")
    env = dict(os.environ, IRON_OFFLINE="1", PATH=os.path.dirname(ironc) + os.pathsep + os.environ["PATH"])
    vg = [] if a.no_valgrind or not shutil.which("valgrind") else [
        "valgrind", "-q", "--error-exitcode=77", "--leak-check=full", "--errors-for-leak-kinds=definite"]
    work = tempfile.mkdtemp(prefix="list_reorder_lent_")

    def run(cmd, cwd):
        return subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=300)
    try:
        lib = lib_text()
        d = os.path.join(work, "lib")
        os.makedirs(os.path.join(d, "src"))
        with open(os.path.join(d, "iron.toml"), "w") as fh:
            fh.write('[package]\nname = "wares"\nversion = "0.1.0"\nentry = "src/lib.iron"\ntype = "lib"\n')
        with open(os.path.join(d, "src", "lib.iron"), "w") as fh:
            fh.write(lib)
        r = run([iron, "build", "--borrow-check=off"], d)
        target = os.path.join(d, "target")
        stub_path = os.path.join(target, "wares.iron-stub")
        if r.returncode or not os.path.exists(stub_path):
            sys.exit("FAIL: the library does not build\n%s%s" % (r.stdout, r.stderr))
        with open(stub_path) as fh:
            stub = fh.read()
        plain = one_source(lib)

        def build(group):
            kind, place, how, jobs = group
            name = "_".join((kind, place, how))
            body = program(kind, place, jobs)
            src = os.path.join(work, name + ".iron")
            exe = os.path.join(work, name + ".bin")
            args = [src, "-o", exe] + a.build_flag
            with open(src, "w") as fh:
                if how == "one":
                    fh.write("import os\n" + plain + body.replace("import os\n", "", 1))
                else:
                    fh.write('-- @file: "wares.iron-stub" @line: 1 @lines: %d\n%s-- @file: "%s.iron" @line: 1\n%s'
                             % (stub.count("\n"), stub, name, body))
                    args = ["--packed-source"] + args + ["-L" + target, "-lwares"]
            r = run([ironc, "build", "--borrow-check=off"] + args, work)
            if r.returncode:
                sys.stdout.write("FAIL %s: does not build\n%s%s\n" % (name, r.stdout[:1200], r.stderr[:1200]))
                return False
            return True

        def cell(job):
            kind, use, change, place, how = job
            name = "_".join(job)
            exe = os.path.join(work, "_".join((kind, place, how)) + ".bin")
            want = model(kind, use, change)
            # (Under valgrind where it goes on: a stop reads nothing more.)
            r = subprocess.run((vg if want and place == "global" else []) + [exe], cwd=work, env=dict(env, CELL="%s_%s" % (use, change)),
                               preexec_fn=no_core, capture_output=True, text=True, errors="replace",
                               timeout=300)
            if "Invalid" in r.stderr or "uninitialised" in r.stderr:
                return "%s: memory error\n%s" % (name, r.stderr[:1200])
            if want is None:
                ok = r.returncode and KINDS[kind][4] in r.stderr and r.stdout == "before\n"
            else:
                ok = r.returncode == 0 and r.stdout == "before\n" + want
            return None if ok else "%s: exit %d, expected %s\n%s%s" % (
                name, r.returncode, "a stop" if want is None else repr(want), r.stdout[:600], r.stderr[:600])

        def builtin(job):
            name, change = job
            _, text, stop = BUILTIN[name]
            r = subprocess.run(vg * (change == "other") + [os.path.join(work, "builtin.bin")], cwd=work,
                               env=dict(env, CELL="%s_%s" % job), preexec_fn=no_core, capture_output=True, text=True,
                               timeout=300)
            if change == "other":
                ok = r.returncode == 0 and r.stdout == "before\n%s\n" % text
            else:
                ok = r.returncode and stop in r.stderr and r.stdout == "before\n"
            return None if ok else "builtin_%s_%s: exit %d\n%s%s" % (
                name, change, r.returncode, r.stdout[:600], r.stderr[:600])
        jobs = [j for j in cells() if a.only in "_".join(j)]
        builtins = [(n, c) for n in BUILTIN for c in ("same", "other") if a.only in "builtin_%s_%s" % (n, c)]
        groups = {}
        for j in jobs:
            groups.setdefault((j[0], j[3], j[4]), []).append(j)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            if not all(list(ex.map(build, [k + (g,) for k, g in groups.items()]))):
                return 1
            bad = [r for r in ex.map(cell, jobs) if r]
            if builtins:
                with open(os.path.join(work, "builtin.iron"), "w") as fh:
                    fh.write(builtin_program())
                r = run([ironc, "build", "--borrow-check=off", "builtin.iron", "-o", "builtin.bin"] + a.build_flag, work)
                if r.returncode:
                    sys.exit("FAIL builtin: does not build\n%s%s" % (r.stdout[:1200], r.stderr[:1200]))
                bad += [r for r in ex.map(builtin, builtins) if r]
        for b in bad:
            print("FAIL " + b)
        stops = sum(model(*j[:3]) is None for j in jobs) + sum(c == "same" for _, c in builtins)
        jobs += builtins
        print("list_reorder_lent: %d of %d runs as expected (%d run, %d stop)"
              % (len(jobs) - len(bad), len(jobs), len(jobs) - stops, stops))
        return 1 if bad or not jobs else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
