#!/usr/bin/env python3
"""The matrix of #4083: the index of an element that an operation is given by its
place, times the operation, times the argument that changes what the index was
read from.

`rows[at[0]].push(next())` pushes to the row that `at[0]` names where the
receiver is written, although `next` changes `at[0]` (manual, 7.5.1: a method
call's receiver first, then its arguments). Every index of INDEXES is 0 before
the operation and 1 after it, so each cell is compared with the same operation on
the row 0. Two forms of each cell: the index written in the place, and named
before it (`val ix = at[0]`), which was wrong as well.

Usage: place_index_order_matrix.py IRONC [--jobs N] [--only REGEX] [--flags "..."]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = r'''
object Cell {
    var n: Int
    var ys: [Int]
    init(n: Int, ys: [Int]) {
        self.n = n
        self.ys = ys.copy()
    }
    func bump(k: Int) { self.n = self.n + k }
    func fill(k: Int) { self.ys.push(k) }
    readonly func seen(k: Int) -> Int { return self.n * 100 + k }
}
object Holder {
    var n: Int
    var ys: [Int]
    var fx: [Int; 2]
    init(n: Int, ys: [Int], fx: [Int; 2]) {
        self.n = n
        self.ys = ys.copy()
        self.fx = fx
    }
}
object Rack {
    var rows: [[Int]]
    var cells: [Cell]
    init(rows: [[Int]], cells: [Cell]) {
        self.rows = rows.copy()
        self.cells = cells.copy()
    }
}
var at = [0, 1]
var fx: [Int; 2] = [0, 1]
var num = 0
var at32: [Int32] = [Int32(0), Int32(1)]
var box = Holder(0, [0, 1], [0, 1])
val sh = shared Holder(0, [0, 1], [0, 1])
func reset() {
    at[0] = 0
    fx[0] = 0
    num = 0
    at32[0] = Int32(0)
    box.ys[0] = 0
    box.fx[0] = 0
    box.n = 0
    sh.n = 0
    sh.ys[0] = 0
    sh.fx[0] = 0
}
func next() -> Int {
    at[0] = 1
    fx[0] = 1
    num = 1
    at32[0] = Int32(1)
    box.ys[0] = 1
    box.fx[0] = 1
    box.n = 1
    sh.n = 1
    sh.ys[0] = 1
    sh.fx[0] = 1
    return 7
}
func add_to(var xs: [Int], k: Int) { xs.push(k) }
func bump_int(var x: Int, k: Int) { x = x * 10 + k }
func reads(xs: [Int], k: Int) -> Int { return xs.len() * 100 + k }
func t(xs: [Int]) -> String {
    var s = ""
    for x in xs { s = s + "{x}," }
    return s
}
func pick(b: Bool) -> Int { if b { return 7 }
 return 9 }
interface Ani {
    func grow(k: Int)
    readonly func size() -> Int
}
object Dog impl Ani {
    var n: Int
    init(n: Int) { self.n = n }
    func grow(k: Int) { self.n = self.n + k }
    readonly func size() -> Int { return self.n }
}
object Cat impl Ani {
    var n: Int
    init(n: Int) { self.n = n }
    func grow(k: Int) { self.n = self.n + 2 * k }
    readonly func size() -> Int { return self.n }
}
object Own {
    var n: Int
    var names: [String]
    init(n: Int) {
        self.n = n
        self.names = ["a{n}"]
    }
    func late(k: Int) {
        val q = next()
        self.n = self.n * 10 + k + q
        self.names.push("b{q}")
    }
}
nocopy object Solo {
    var n: Int
    init(n: Int) { self.n = n }
    func late(k: Int) {
        val q = next()
        self.n = self.n * 10 + k + q
    }
}
func late_add(var xs: [Int], k: Int) {
    val q = next()
    xs.push(k + q)
}
func late_int(var x: Int, k: Int) {
    val q = next()
    x = x * 10 + k + q
}
func call_with(f: func(Int) -> Void, k: Int) { f(k) }
enum Shape {
    Dot,
    Many([Int])
}
'''

# `@` in an operation is the index, `$` the argument.
INDEXES = {
    'glist': 'at[0]',
    'gfixed': 'fx[0]',
    'gnum': 'num',
    'gfield': 'box.n',
    'gfieldlist': 'box.ys[0]',
    'gfieldfx': 'box.fx[0]',
    'shn': 'sh.n',
    'shlist': 'sh.ys[0]',
    'shfx': 'sh.fx[0]',
    'plus': 'at[0] + 0',
    'minus': '1 - at[1] + at[0]',
    'nested': 'at[at[0]]',
    'shplus': 'sh.n * 1',
    'loc': 'loc[0]',
    'cast': 'Int(at32[0])',
}

ARGUMENTS = {
    'call': 'next()',
    'sum': '(1 + next())',
    'and': 'pick(num == 0 and next() == 7)',
}

# name: (what comes before, the operation, what is printed after)
OPERATIONS = {
    'push': ('    var rows = [[0], [10]]\n',
        'rows[@].push($)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'insert': ('    var rows = [[0], [10]]\n',
        'rows[@].insert(0, $)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'contains': ('    var rows = [[0], [10]]\n',
        'println("{rows[@].contains($ + 3)}")',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'set': ('    var rows = [[0], [10]]\n',
        'rows[@].set(0, $)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'remove': ('    var rows = [[0], [10]]\n',
        'rows[@].remove($ % 1)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'fxpush': ('    var rows: [[Int]; 2] = [[0], [10]]\n',
        'rows[@].push($)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'bump': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'cells[@].bump($)',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'fill': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'cells[@].fill($)',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'ysput': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'cells[@].ys.push($)',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'seen': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'println("{cells[@].seen($)}")',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'vararg': ('    var rows = [[0], [10]]\n',
        'add_to(rows[@], $)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'varfield': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'bump_int(cells[@].n, $)',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'varys': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'add_to(cells[@].ys, $)',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'varint': ('    var zs = [1, 2]\n',
        'bump_int(zs[@], $)',
        '    println("{t(zs)}")\n'),
    'arg': ('    var rows = [[0], [10]]\n',
        'println("{reads(rows[@], $)}")',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'cube': ('    var cube = [[[0], [1]], [[2], [3]]]\n',
        'cube[@][@].push($)',
        '    println("{t(cube[0][0])} {t(cube[0][1])} {t(cube[1][0])} {t(cube[1][1])}")\n'),
    'rack': ('    var r = Rack([[0], [10]], [Cell(1, [0]), Cell(2, [1])])\n',
        'r.rows[@].push($)',
        '    println("{t(r.rows[0])} {t(r.rows[1])}")\n'),
    'srack': ('    val r = shared Rack([[0], [10]], [Cell(1, [0]), Cell(2, [1])])\n',
        'r.cells[@].bump($)',
        '    println("{r.cells[0].n} {r.cells[1].n}")\n'),
    'loop': ('    var rows = [[0], [10]]\n',
        'for q in range(2) { rows[@].push($) }',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'argandor': ('    var rows = [[0], [10]]\n',
        'rows[@].push(pick(num == 0 and $ > 0 or num == 5))',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'iface': ('    var zoo: [Ani] = [Dog(1), Cat(2)]\n',
        'zoo[@].grow($)',
        '    println("{zoo[0].size()} {zoo[1].size()}")\n'),
    'own': ('    var owns = [Own(1), Own(2)]\n',
        'owns[@].late($)',
        '    println("{owns[0].n} {owns[1].n} {owns[0].names.len()} {owns[1].names.len()}")\n    owns[0].names.push("z")\n    owns.push(Own(3))\n'),
    'ownq': ('    var owns = [Own(1), Own(2)]\n',
        'owns[@].late(3)',
        '    println("{owns[0].n} {owns[1].n}")\n    owns[1].names.push("z")\n    owns.push(Own(3))\n'),
    'solo': ('    var solos: [Solo] = []\n    solos.push(Solo(1))\n    solos.push(Solo(2))\n',
        'solos[@].late($)',
        '    println("{solos[0].n} {solos[1].n}")\n    solos.push(Solo(3))\n'),
    'latevar': ('    var rows = [[0], [10]]\n',
        'late_add(rows[@], 3)',
        '    println("{t(rows[0])} {t(rows[1])}")\n    rows[0].push(1)\n    rows[1].push(1)\n    rows.push([4])\n'),
    'lateint': ('    var zs = [1, 2]\n',
        'late_int(zs[@], $)',
        '    println("{t(zs)}")\n    zs.push(3)\n'),
    'forrow': ('    var rows = [[5, 6], [10, 11]]\n',
        'for x in rows[@] { println("{x} {$}") }',
        '    rows[0].push(1)\n    rows[1].push(1)\n    rows.push([4])\n'),
    'fornest': ('    var rows = [[5, 6], [10, 11]]\n',
        'for q in range(2) { for x in rows[@] { println("{x} {$}") } }',
        '    rows[1].push(1)\n'),
    'match': ('    var ss = [Shape.Many([1, 2]), Shape.Dot]\n',
        'match ss[@] {\n        Shape.Many(xs) -> { println("{$} {xs.len()} {xs[0]}") }\n        Shape.Dot -> { println("dot") }\n    }',
        ''),
    'capture': ('    var rows = [[0], [10]]\n',
        'call_with(func(k) { rows[@].push(k + $) }, 1)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'handles': ('    val hs = [shared Cell(1, [0]), shared Cell(2, [1])]\n',
        'hs[@].fill($)',
        '    println("{t(hs[0].ys)} {t(hs[1].ys)}")\n'),
    'handleys': ('    val hs = [shared Cell(1, [0]), shared Cell(2, [1])]\n',
        'hs[@].ys.push($)',
        '    println("{t(hs[0].ys)} {t(hs[1].ys)}")\n'),
    'handlesn': ('    val hs = [shared Cell(1, [0]), shared Cell(2, [1])]\n',
        'bump_int(hs[@].n, $)',
        '    println("{hs[0].n} {hs[1].n}")\n'),
    'optional': ('    var os: [Cell?] = [Cell(1, [0]), Cell(2, [1])]\n',
        'println("{os[@] == null} {$}")',
        ''),
    'rowset': ('    var rows = [[0], [10]]\n',
        'rows[@][0] = $',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'fieldset': ('    var cells = [Cell(1, [0]), Cell(2, [1])]\n',
        'cells[@].n = $',
        '    println("{cells[0].n} {cells[1].n} {t(cells[0].ys)} {t(cells[1].ys)}")\n'),
    'pop': ('    var rows = [[0], [10]]\n',
        'println("{rows[@].pop() + $} ")',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'map': ('    var rows = [[0], [10]]\n',
        'println("{rows[@].map(func(x: Int) -> Int { return x + $ })[0]}")',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'view': ('    var rows = [[0], [10]]\n',
        'println("{rows[@].view()[$ % 1]}")',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'nestarg': ('    var rows = [[0], [10]]\n',
        'rows[@].push(rows[@].len() + $)',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
    'second': ('    var rows = [[0], [10]]\n',
        'rows[at32[1] - at32[1] + 0].push(reads(rows[@], $))',
        '    println("{t(rows[0])} {t(rows[1])}")\n'),
}

# `place = value` runs the value first: the index is read after it.
VALUE_FIRST = {"rowset", "fieldset"}


def body(index, op, arg, form):
    """The statements of one cell. form: written, named or expected."""
    before, text, after = OPERATIONS[op]
    source, argument = INDEXES[index], ARGUMENTS[arg]
    text = text.replace("$", argument)
    later = "0" if index == "loc" else "1"      # nothing changes `loc`
    if form == "written" or (form == "named" and op in VALUE_FIRST):
        run = "    " + text.replace("@", source)
    elif form == "named":
        if op == "loop":
            run = f"    for q in range(2) {{\n        val ix = {source}\n        rows[ix].push({argument})\n    }}"
        elif op == "fornest":
            run = (f"    for q in range(2) {{\n        val ix = {source}\n"
                   f"        for x in rows[ix] {{ println(\"{{x}} {{{argument}}}\") }}\n    }}")
        else:
            run = f"    val ix = {source}\n    " + text.replace("@", "ix")
    elif op == "loop":
        run = f"    rows[0].push({argument})\n    rows[{later}].push({argument})"
    elif op == "fornest":
        run = "\n".join(f"    for x in rows[{row}] {{ println(\"{{x}} {{{argument}}}\") }}" for row in ("0", later))
    else:
        run = "    " + text.replace("@", later if op in VALUE_FIRST else "0")
    local = "    var loc = [0, 1]\n" if index == "loc" else ""
    return "    reset()\n" + before + local + run + "\n" + after


def run_operation(ironc, flags, op):
    cells = [(index, arg) for index in INDEXES for arg in ARGUMENTS]
    forms = ("expected", "written", "named")
    source, main = HEAD, "func main() {\n"
    for n, (index, arg) in enumerate(cells):
        for form in forms:
            source += f"func cell_{n}_{form}() {{\n{body(index, op, arg, form)}}}\n"
            main += f'    println("#{n} {form}")\n    cell_{n}_{form}()\n'
    with tempfile.TemporaryDirectory() as work:
        with open(os.path.join(work, "cell.iron"), "w") as out:
            out.write(source + main + "}\n")
        built = subprocess.run([ironc, "build", *flags, "cell.iron", "-o", "cell"], cwd=work,
                               capture_output=True, text=True)
        if built.returncode != 0:
            return [f"{op}: does not build: {(built.stderr + built.stdout)[-1500:]}"], 0
        ran = subprocess.run([os.path.join(work, "cell")], capture_output=True, text=True)
    got = {}
    for part in ran.stdout.split("#")[1:]:
        head, _, text = part.partition("\n")
        n, form = head.split()
        got[int(n), form] = text
    failed = []
    if ran.returncode != 0:
        failed.append(f"{op}: exit {ran.returncode}: {ran.stderr[-500:]}")
    for n, (index, arg) in enumerate(cells):
        want = got.get((n, "expected"))
        for form in ("written", "named"):
            if want is None or got.get((n, form)) != want:
                failed.append(f"{op}, index {INDEXES[index]} {form}, argument {ARGUMENTS[arg]}: "
                              f"{got.get((n, form))!r}, expected {want!r}")
    return failed, 2 * len(cells)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("ironc")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--only", default="")
    parser.add_argument("--flags", default="")
    args = parser.parse_args()
    ops = [op for op in OPERATIONS if re.search(args.only, op)]
    failed, cells = [], 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        ironc = os.path.abspath(args.ironc)
        for bad, count in pool.map(lambda op: run_operation(ironc, args.flags.split(), op), ops):
            failed += bad
            cells += count
    for line in failed:
        print(line)
    if failed or not cells:
        print(f"place_index_order_matrix: {len(failed)} of {cells} cells failed")
        return 1
    print(f"place_index_order_matrix OK: {cells} cells of {len(ops)} operations")
    return 0


if __name__ == "__main__":
    sys.exit(main())
