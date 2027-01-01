#!/usr/bin/env python3
"""What sort_by() owes the values it moves (#4113).

A sort_by moves the elements of a list where they are, as a reverse() does,
for any order. It moved the bytes of a list kept in columns as if they were
rows, and it left behind what holds an element: an arm or a round that was
reading the list of an element that moved read it after it was freed.

  FIXTURES  programs of the repository that reverse a list under a hold,
            built as they are and with each reverse() written as a sort_by()
            whose keys count down, which is the same order: both print the
            same and end the same.
  ORDERS    every order of three elements, in rows and in columns, sorted
            under an arm that holds the list of one of them; then the
            element at each index is replaced. A model says what is printed.
            (A reverse is its own inverse; these orders are not.)
  COLUMNS   members of every size in columns, against the same in rows.

usage: sort_by_reorders.py IRONC [--jobs N]
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
# file -> {the list: the type of its elements}
FIXTURES = {
    "match_held/reverse_element": {"gx": "Bag", "k.bags": "Bag", "odd": "Bag", "shelves": "Shelf"},
    "match_held/reverse_columns": {"rows": "Shelf", "shelves": "Shelf"},
    "for_round_iface/reverse_then_assign": {"xs": "Shape"},
    "operand_kept/changed_reversed_list_loop_variable": {"hosts": "Host"},
    "operand_kept/kept_loop_variable_nocopy_elsewhere": {"hosts": "Host"},
    "borrow_accept/for_round_drop_parts": {"store.xs": "Token"},
}
COUNTDOWN = """
var sort_seq: Int = 0
func sort_countdown() -> Int {
    sort_seq -= 1
    return sort_seq
}
"""

ORDER = """
enum Bag {
    Items([Int]),
    None
}
object Shelf {
    var name: String
    var bag: Bag
    var at: Int
    init(n: Int, at: Int) {
        self.name = "shelf {n}"
        self.bag = Bag.Items([n, n + 1])
        self.at = at
    }
}
var xs: [Shelf, layout: LAYOUT] = [Shelf(10, K0), Shelf(20, K1), Shelf(30, K2)]
func act() {
    xs.sort_by(func(s: Shelf) -> Int { return s.at })
    xs[PUT].bag = Bag.Items([7, 8, 9])
}
func run(f: func() -> Void) {
    match xs[HELD].bag {
        Bag.Items(v) -> {
            f()
            println("{v[0]} {v[1]} {v.len()}")
        }
        Bag.None -> { println("none") }
    }
}
func main() {
    run(act)
    for x in xs {
        match x.bag {
            Bag.Items(v) -> { println("{x.name} {v[0]}") }
            Bag.None -> { println("none") }
        }
    }
}
"""

COLUMNS = """
interface Shape { readonly func area() -> Int }
object Dot impl Shape {
    val r: Int
    readonly func area() -> Int { return self.r }
}
object Wide impl Shape {
    val a: Int
    val b: Int
    val c: Int
    readonly func area() -> Int { return self.a + self.b + self.c }
}
object Row {
    val on: Bool
    val tag: String
    val small: Int8
    val list: [Int]
    val four: [Int32; 3]
    val px: Float
    val may: String?
    val shape: Shape
    val group: Int
    init(i: Int) {
        self.on = i % 3 == 0
        self.tag = "row {i}"
        self.small = Int8(i % 100)
        self.list = [i, i * 2]
        self.four = [Int32(i), Int32(i + 1), Int32(i + 2)]
        self.px = Float(i) / 2.0
        if i % 2 == 0 { self.may = "may {i}" } else { self.may = null }
        if i % 2 == 0 { self.shape = Dot(i) } else { self.shape = Wide(i, i, i) }
        self.group = i * 41 % 7
    }
}
nocopy object Token {
    val id: Int
    val name: String
    init(id: Int) {
        self.id = id
        self.name = "token {id}"
    }
    drop { println("drop {self.name}") }
}
func text(s: String?) -> String {
    if s == null { return "no" }
    return s
}
func show(xs: [Row]) {
    for r in xs {
        println("{r.on} {r.tag} {r.small} {r.list[1]} {r.four[2]} {r.px} {text(r.may)} {r.shape.area()} {r.group}")
    }
}
func by_name(var xs: [Row]) { xs.sort_by(func(r: Row) -> String { return r.tag }) }
func main() {
    var rows: [Row, layout: LAYOUT] = []
    for i in range(300) { rows.push(Row(i)) }
    rows.sort_by(func(r: Row) -> Int { return r.group })
    show(rows)
    by_name(rows)
    show(rows)
    rows.sort_by(func(r: Row) -> Float { return 0.0 - r.px })
    rows.push(Row(300))
    show(rows)
    var tokens: [Token, layout: LAYOUT] = [Token(3), Token(1), Token(2)]
    tokens.sort_by(func(t: Token) -> Int { return t.id })
    for t in tokens { println("{t.name}") }
}
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ironc")
    ap.add_argument("--jobs", type=int, default=2)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    vg = ["valgrind", "-q", "--error-exitcode=77", "--leak-check=full",
          "--errors-for-leak-kinds=definite"] if shutil.which("valgrind") else []
    work = tempfile.mkdtemp(prefix="sort_by_reorders_")

    def run(name, text):
        """(how it ended, what it printed, the line of a stop)"""
        src, exe = os.path.join(work, name + ".iron"), os.path.join(work, name + ".bin")
        with open(src, "w") as fh:
            fh.write(text)
        r = subprocess.run([ironc, "build", "--borrow-check=off", src, "-o", exe], cwd=work,
                           capture_output=True, text=True, errors="replace", timeout=300)
        if r.returncode:
            return "does not build", "".join(re.findall(r"error\[.*\n.*\n", r.stdout + r.stderr))[:1500], ""
        r = subprocess.run(vg + [exe], cwd=work, capture_output=True, text=True, errors="replace", timeout=300)
        os.remove(exe)
        if "== Invalid" in r.stderr or "uninitialised" in r.stderr or r.returncode == 77:
            return "memory error", r.stdout, r.stderr[:1500]
        return r.returncode, r.stdout, "".join(l for l in r.stderr.splitlines() if l.startswith("iron:"))

    def fixture(name):
        with open(os.path.join(HERE, name + ".iron")) as fh:
            text = fh.read()
        swapped = text
        for place, elem in FIXTURES[name].items():
            assert place + ".reverse()" in swapped, (name, place)
            swapped = swapped.replace(place + ".reverse()",
                                      place + ".sort_by(func(e: %s) -> Int { return sort_countdown() })" % elem)
        base = name.replace("/", "_")
        want, got = run(base, text), run(base + "_sorted", swapped + COUNTDOWN)
        bad = want[0] in ("does not build", "memory error") or got != want
        return "%s: reverse() %r, sort_by() %r" % (name, want, got) if bad else None

    def order(job):
        layout, keys, held, put = job
        text = ORDER.replace("LAYOUT", layout).replace("HELD", str(held)).replace("PUT", str(put))
        for i, k in enumerate(keys):
            text = text.replace("K%d" % i, str(k))
        at = sorted(range(3), key=lambda i: keys[i])
        n = [10, 20, 30]
        want = "%d %d 2\n" % (n[held], n[held] + 1) + "".join(
            "shelf %d %d\n" % (n[i], 7 if slot == put else n[i]) for slot, i in enumerate(at))
        got = run("order_%s_%s_%d_%d" % (layout, "".join(map(str, keys)), held, put), text)
        return None if got == (0, want, "") else "%r: %r, expected %r" % (job, got, want)

    def columns(_):
        rows, cols = (run("columns_" + l, COLUMNS.replace("LAYOUT", l)) for l in ("aos", "soa"))
        ok = rows[0] == 0 and rows == cols and rows[1].count("\n") == 300 + 300 + 301 + 3 + 3
        return None if ok else "columns: rows %r\ncolumns %r" % (
            (rows[0], rows[1][-600:], rows[2]), (cols[0], cols[1][-600:], cols[2]))
    try:
        jobs = [(fixture, f) for f in FIXTURES] + [(columns, None)] + [
            (order, j) for j in itertools.product(("aos", "soa"), itertools.permutations((1, 2, 3)), range(3), range(3))]
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for b in ex.map(lambda j: j[0](j[1]), jobs) if b]
        for b in bad:
            print("FAIL " + b)
        print("sort_by_reorders: %d of %d as expected%s" % (len(jobs) - len(bad), len(jobs), "" if vg else " (no valgrind)"))
        return 1 if bad else 0
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
