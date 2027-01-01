#!/usr/bin/env python3
"""A value that keeps `nocopy` objects in a list the value does not own by a
field of its own: the list is in an array of fixed size, a bounded vector, an
optional field or the payload of an enum (#4238).

Code that may change the place such a value was read from runs while the
value is used: in the round of a `for` loop over it, and while a call it was
given to runs. What the value owns is then kept (pinned), as for a value with
the list in a field (`plain`, the twin of every shape). A copy would have the
same `nocopy` objects as the value, and both would drop them.

  shape   where the list of `nocopy` objects is
  way     what uses the value while the code runs
  change  none    the code changes nothing that matters: the program prints
                  what this script computes, without a memory error
          whole   it gives the place another value
          rows    it gives the part with the list another value
          clear   it clears the list
  A change stops a build without the borrow checker with the message of the
  pin, or the loop goes on with the value it had (an enum, which is parked);
  the checker rejects it (E0377).
  A view of a String beside the list, in a parameter (`view`), is E0377 on
  every build when the call replaces that String.

Each program that compiles is run under valgrind, where there is one.

Usage: nocopy_list_lent_matrix.py IRONC [--jobs N] [--only REGEX]
       [--expect-broken]
--expect-broken: for a compiler without the fix; fails if every program does
what it should.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

PINNED = "list changed while a pointer to one of its elements is in use"

TYPES = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
nocopy object Nc {
    var tags: [String]
    init(s: String) { self.tags = [s] }
    readonly func size() -> Int { return self.tags[0].len() }
}
object Row {
    var l: [Nc]
    var s: [String]
    init(i: Int) {
        self.l = [Nc(name(i)), Nc(name(i + 1))]
        self.s = [name(i)]
    }
}
enum En { Empty, Some([Nc]) }
'''

# shape: type of the field `rows`, its value, what is read of it, the value
# read, the list in it to clear (None: the language has no such statement),
# the String beside the list to look at.
SHAPES = {
    "plain":      ("[Nc]", "[Nc(name(i))]", "rows[0].size()", 38, "rows", None),
    "bound_row":  ("[Row; <=3]", "[Row(i)]", "rows[0].l[0].size()", 38, "rows[0].l", "rows[0].s[0]"),
    "fixed_row":  ("[Row; 1]", "[Row(i)]", "rows[0].l[0].size()", 38, "rows[0].l", "rows[0].s[0]"),
    "bound_list": ("[[Nc]; <=3]", "[[Nc(name(i)), Nc(name(i + 1))]]", "rows[0][1].size()", 38, "rows[0]", None),
    "fixed_list": ("[[Nc]; 1]", "[[Nc(name(i)), Nc(name(i + 1))]]", "rows[0][1].size()", 38, "rows[0]", None),
    "nest":       ("[[Row; 1]; 1]", "[[Row(i)]]", "rows[0][0].l[0].size()", 38, "rows[0][0].l", "rows[0][0].s[0]"),
    "optional":   ("[Nc]?", "[Nc(name(i))]", "n", None, None, None),
    "enum":       ("En", "En.Some([Nc(name(i))])", "n", None, None, None),
    "enum_array": ("[En; 1]", "[En.Some([Nc(name(i))])]", "n", None, None, None),
}

# way: type of the list, the body of `go`, which elements it reads.
WAYS = {
    "loop_list":  ("[Vec]", "for x in s.xs {\n        d.hook.run()\n        println(\"r {x.READ}\")\n    }", (1, 2)),
    "loop_fixed": ("[Vec; 2]", "for x in s.xs {\n        d.hook.run()\n        println(\"r {x.READ}\")\n    }", (1, 2)),
    "loop_bound": ("[Vec; <=3]", "for x in s.xs {\n        d.hook.run()\n        println(\"r {x.READ}\")\n    }", (1, 2)),
    "loop_soa":   ("[Vec, layout: soa]", "for x in s.xs {\n        d.hook.run()\n        println(\"r {x.READ}\")\n    }", (1, 2)),
    "loop_arg":   ("[Vec]", "for x in s.xs { println(\"r {use(x, d)}\") }", (1, 2)),
    "stage":      ("[Vec]", "val q = s.xs.map(func(v: Vec) -> Int {\n        d.hook.run()\n        return v.READ\n    })\n"
                            "    println(\"r {q[0]}\")\n    println(\"r {q[1]}\")", (1, 2)),
    "arg":        ("[Vec]", "println(\"r {use(s.xs[0], d)}\")", (1,)),
    "relay":      ("[Vec]", "println(\"r {relay(s.xs[0], d)}\")", (1,)),
    "method":     ("[Vec]", "println(\"r {s.xs[0].read(d)}\")", (1,)),
    "closure":    ("[Vec]", "val f = func(v: Vec) -> Int {\n        var h: Hook = Change()\n        h.run()\n        return v.READ\n    }\n"
                            "    println(\"r {f(s.xs[0])}\")", (1,)),
    "interface":  ("[Vec]", "val u: User = Reader()\n    println(\"r {u.take_it(s.xs[0], d)}\")", (1,)),
}
CHANGED_WAYS = ("loop_list", "loop_fixed", "loop_bound", "stage", "arg", "relay")


def program(shape, way, change):
    t, v, read, _, lst, _ = SHAPES[shape]
    xs, body, _ = WAYS[way]
    todo = {"none": "s.hits += 1", "whole": "s.xs[0] = Vec(7)", "rows": "s.xs[0].rows = fresh(7)",
            "clear": "s.xs[0].%s.clear()" % lst}[change]
    return TYPES + '''object Vec {
    var n: Int
    var rows: %s
    init(i: Int) {
        self.n = i
        self.rows = %s
    }
    readonly func read(var d: Driver) -> Int {
        d.hook.run()
        return self.READ
    }
}
func fresh(i: Int) -> %s { return %s }
interface Hook { func run() }
interface User { readonly func take_it(v: Vec, var d: Driver) -> Int }
object Store {
    var xs: %s
    var hits: Int
    init() {
        self.xs = [Vec(1), Vec(2)]
        self.hits = 0
    }
}
var g: shared Store = shared Store()
object Change impl Hook {
    var k: Int
    init() { self.k = 0 }
    func run() {
        if self.k == 0 {
            self.k = 1
            val s = g
            %s
        }
    }
}
object Reader impl User {
    var k: Int
    init() { self.k = 0 }
    readonly func take_it(v: Vec, var d: Driver) -> Int {
        d.hook.run()
        return v.READ
    }
}
object Driver {
    var hook: Hook
    init() { self.hook = Change() }
}
func use(v: Vec, var d: Driver) -> Int {
    d.hook.run()
    return v.READ
}
func relay(v: Vec, var d: Driver) -> Int { return use(v, d) }
func go(s: shared Store, var d: Driver) {
    %s
}
func main() {
    var d = Driver()
    go(g, d)
    println("end {g.xs[0].n}")
}
'''.replace("READ", read) % (t, v, t, v, xs, todo, body.replace("READ", read))


def view_program(shape):
    t, v, _, _, _, beside = SHAPES[shape]
    return TYPES + '''object Vec {
    var rows: %s
    init(i: Int) { self.rows = %s }
}
var g: Vec = Vec(1)
func change() { g.%s = name(77) }
func look(v: Vec) {
    val w = v.%s.bytes()
    change()
    println("{w[0]}")
}
func main() { look(g) }
''' % (t, v, beside, beside)


def cells():
    for shape in SHAPES:
        for way in WAYS:
            yield shape, way, "none"
            if way in CHANGED_WAYS:
                for change in ("whole", "rows", "clear"):
                    if change != "clear" or SHAPES[shape][4]:
                        yield shape, way, change
        if SHAPES[shape][5]:
            yield shape, "view", "string"


def judge(ironc, valgrind, root, cell):
    shape, way, change = cell
    name = "-".join(cell)
    here = os.path.join(root, name)
    os.mkdir(here)
    src = os.path.join(here, "p.iron")
    with open(src, "w") as f:
        f.write(view_program(shape) if way == "view" else program(shape, way, change))
    wrong = []
    for mode in ("off", "on"):
        exe = os.path.join(here, mode)
        b = subprocess.run([ironc, "build", "--borrow-check=" + mode, src, "-o", exe], cwd=here,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        codes = set(re.findall(r"error\[(E\d+)\]", b.stdout))
        if way == "view" or (change != "none" and mode == "on"):
            if b.returncode == 0 or codes != {"E0377"}:
                wrong.append("%s %s: expected E0377, got %s" % (name, mode, codes or "a program"))
            continue
        if b.returncode != 0:
            wrong.append("%s %s: does not build: %s" % (name, mode, b.stdout[:400]))
            continue
        r = subprocess.run(valgrind + [exe], cwd=here, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           text=True, errors="replace")
        if "Invalid " in r.stderr or r.returncode == 99:
            wrong.append("%s %s: memory error: %s" % (name, mode, r.stderr[:400]))
            continue
        want = ["r %d" % (SHAPES[shape][3] or i) for i in WAYS[way][2]]
        want = "\n".join(want + ["end %d" % (7 if change == "whole" else 1)]) + "\n"
        parked = shape.startswith("enum") and way.startswith("loop")
        if change == "none" or parked:
            if r.returncode != 0 or r.stdout != want:
                wrong.append("%s %s: exit %d, printed %r, expected %r: %s"
                             % (name, mode, r.returncode, r.stdout, want, r.stderr[:300]))
        elif r.returncode == 0 or PINNED not in r.stderr:
            wrong.append("%s %s: exit %d, expected the stop of the pin: %s"
                         % (name, mode, r.returncode, r.stderr[:300]))
    shutil.rmtree(here)
    return wrong


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("--only", default="")
    ap.add_argument("--expect-broken", action="store_true")
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    valgrind = []
    if shutil.which("valgrind"):
        valgrind = ["valgrind", "-q", "--error-exitcode=99", "--leak-check=full",
                    "--errors-for-leak-kinds=definite"]
    todo = [c for c in cells() if re.search(args.only, "-".join(c))]
    root = tempfile.mkdtemp(prefix="nocopy_list_lent_")
    wrong = []
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for found in pool.map(lambda c: judge(ironc, valgrind, root, c), todo):
                wrong += found
    finally:
        shutil.rmtree(root, ignore_errors=True)
    for w in wrong:
        print(w)
    if args.expect_broken:
        print("%d wrong of %d programs" % (len(wrong), len(todo)))
        return 0 if wrong else 1
    if wrong or not todo:
        print("nocopy_list_lent_matrix FAILED: %d wrong of %d programs" % (len(wrong), len(todo)))
        return 1
    print("nocopy_list_lent_matrix OK: %d programs%s" % (len(todo), "" if valgrind else ", no valgrind"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
