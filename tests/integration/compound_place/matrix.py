#!/usr/bin/env python3
"""What the place of a compound assignment is found by, changed by its value
(#4035).

`place op= value` evaluates the expressions of the place first, once, then
the value (manual, section 7.5.1). An index that is a name, a field or a
calculation was read twice instead, before the value and after it, so where
the value changed it one element was read and another was written. The same
for a handle or a view the place is reached through.

Cells: every PLACE (what is written, and where the index stands in it) with
every INDEX (what the index is and what changes it) and every VALUE (how the
code that changes it runs in the value). Each cell prints the numbers of its
place; all of them must be those of the element the index named first. The
cells are functions of one program per place, built with the checker off,
on and strict.

Then the handles and views (REFERS): the object or list that is read is the
one that is written, and an object whose last handle the value replaced ends
right after the assignment. The checker rejects the handles (E0377), so
these run with it off; the views are accepted and run in every mode.
Last the values nobody named that a place is found by (TEMPS).

Usage: matrix.py IRONC WORK_DIR [-j N]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object P {
    var n: Int
    var xs: [Int]
    init(n: Int) {
        self.n = n
        self.xs = [n, n + 1]
    }
}
object Cur {
    var i: Int
    init() { self.i = 0 }
    func step() -> Int {
        self.i += 1
        return 10
    }
}
object Box2 {
    var xs: [Int]
    init() { self.xs = [1, 100] }
}
var N = 0
var IX = [0, 0]
var C = Cur()
func bump() -> Int {
    N += 1
    return 10
}
func bump_ix() -> Int {
    IX[0] = 1
    return 10
}
func by(var i: Int) -> Int {
    i += 1
    return 10
}
func hstep(h: shared Cur) -> Int {
    h.i += 1
    return 10
}
func same(n: Int) -> Int { return n }
func may(n: Int) -> Result[Int, String] { return Result.Ok(n) }
'''

# index -> (statements before, the index, the call that changes it)
INDEXES = {
    'global': ('N = 0', 'N', 'bump()'),
    'calc': ('N = 0', 'N * 1 + 0', 'bump()'),
    'negated': ('N = 0', '-N + 2 * N', 'bump()'),
    'element': ('IX = [0, 0]', 'IX[0]', 'bump_ix()'),
    'field': ('var c = Cur()', 'c.i', 'c.step()'),
    'global_field': ('C = Cur()', 'C.i', 'C.step()'),
    'handle_field': ('val h = shared Cur()', 'h.i', 'hstep(h)'),
    'captured': ('var k = 0\n    val f = func() -> Int {\n        k += 1\n        return 10\n    }', 'k', 'f()'),
    'var_arg': ('var j = 0', 'j', 'by(j)'),
}

VALUES = {
    'call': '%s',
    'sum': '1 + %s - 1',
    'nested': 'same(%s)',
    'convert': 'Int(Float(%s))',
    'element': '[0, 10][%s - 9]',
    'try': 'try may(%s)',
}

# place -> (declaration, the place for an index, what is printed, expected)
PLACES = {
    'list': ('var xs = [1, 100]', 'xs[{}]', '{xs[0]} {xs[1]}', '11 100'),
    'fixed': ('var xs: [Int; 2] = [1, 100]', 'xs[{}]', '{xs[0]} {xs[1]}', '11 100'),
    'object': ('var ps = [P(1), P(100)]', 'ps[{}].n', '{ps[0].n} {ps[1].n}', '11 100'),
    'inner': ('var ps = [P(1), P(100)]', 'ps[{}].xs[1]', '{ps[0].xs[1]} {ps[1].xs[1]}', '12 101'),
    'row': ('var g = [[1, 2], [3, 4]]', 'g[{}][1]', '{g[0][1]} {g[1][1]}', '12 4'),
    'column': ('var g = [[1, 2], [3, 4]]', 'g[1][{}]', '{g[1][0]} {g[1][1]}', '13 4'),
    'both': ('var g = [[1, 2], [3, 4]]', 'g[{0}][{0}]', '{g[0][0]} {g[1][1]}', '11 4'),
    'handle': ('val b = shared Box2()', 'b.xs[{}]', '{b.xs[0]} {b.xs[1]}', '11 100'),
    'handles': ('var hs = [shared P(1), shared P(100)]', 'hs[{}].n', '{hs[0].n} {hs[1].n}', '11 100'),
    'view': ('var xs = [1, 100]\n    var v = xs.view_mut()', 'v[{}]', '{v[0]} {v[1]}', '11 100'),
    'string': ('var ss = ["1", "100"]', 'ss[{}]', '{ss[0]} {ss[1]}', '110 100'),
}


def cells(place):
    decl, target, shown, want = PLACES[place]
    src, main, expect = HEAD, '', []
    for iname, (before, ix, change) in INDEXES.items():
        for vname, value in VALUES.items():
            if place == 'string':
                if vname != 'call':
                    continue
                value = '"{%s}"'
            name = '%s_%s' % (iname, vname)
            gives, end = (' -> Result[Int, String]', '    return Result.Ok(0)\n') if vname == 'try' else ('', '')
            src += 'func cell_%s()%s {\n    %s\n    %s\n    %s += %s\n    println("%s: %s")\n%s}\n' % (
                name, gives, before, decl, target.format(ix), value % change, name, shown, end)
            main += '    cell_%s()\n' % name
            expect.append('%s: %s' % (name, want))
    # An index further on changes the one before it; every operator.
    if place == 'row':
        src += '''func one() -> Int {
    N += 1
    return 1
}
func later_index() {
    N = 0
    var g = [[1, 2], [3, 4]]
    g[N][one()] += 10
    println("later index: {g[0][1]} {g[1][1]}")
}
'''
        main += '    later_index()\n'
        expect.append('later index: 12 4')
    if place == 'list':
        for k, (op, res) in enumerate((('-=', 30), ('*=', 400), ('/=', 4), ('&=', 8), ('|=', 42),
                                       ('^=', 34), ('<<=', 40960), ('>>=', 0))):
            src += 'func op_%d() {\n    N = 0\n    var xs = [40, 7]\n    xs[N] %s bump()\n' \
                   '    println("op %d: {xs[0]} {xs[1]}")\n}\n' % (k, op, k)
            main += '    op_%d()\n' % k
            expect.append('op %d: %d 7' % (k, res))
    return src + 'func main() {\n' + main + '}\n', expect


HANDLES = '''object P {
    var n: Int
    val id: Int
    init(n: Int, id: Int) {
        self.n = n
        self.id = id
    }
    drop { println("drop {self.id} n={self.n}") }
}
object Q {
    var p: shared P
    init(p: shared P) { self.p = p }
    func seat() -> Int {
        self.p = shared P(500, 8)
        return 10
    }
    func run() {
        self.p.n += self.seat()
        println("self {self.p.n}")
    }
}
var H = shared P(1, 1)
var A: [shared P] = []
func seat() -> Int {
    H = shared P(500, 2)
    return 10
}
func seat_elem() -> Int {
    A[0] = shared P(500, 4)
    return 10
}
func seat_field(q: shared Q) -> Int {
    q.p = shared P(500, 6)
    return 10
}
func main() {
    H.n += seat()
    println("global {H.n}")
    A.push(shared P(1, 3))
    A[0].n += seat_elem()
    println("element {A[0].n}")
    val q = shared Q(shared P(1, 5))
    q.p.n += seat_field(q)
    println("field {q.p.n}")
    var o = Q(shared P(1, 7))
    o.run()
    var l = shared P(1, 9)
    val f = func() -> Int {
        l = shared P(500, 10)
        return 10
    }
    l.n += f()
    println("captured {l.n}")
    val kept = H
    H.n += seat()
    println("kept {kept.n} {H.n}")
}
'''
HANDLES_WANT = ['drop 1 n=11', 'global 500', 'drop 3 n=11', 'element 500', 'drop 5 n=11', 'field 500',
                'drop 7 n=11', 'self 500', 'drop 9 n=11', 'captured 500', 'kept 510 500']

VIEWS = '''func reseat(var m: ViewMut[Int], n: ViewMut[Int]) -> Int {
    m = n
    return 10
}
func go(var m: ViewMut[Int], n: ViewMut[Int]) {
    m[0] += reseat(m, n)
    println("view {m[0]} {n[0]}")
}
func main() {
    var a = [1, 2]
    var b = [100, 200]
    var v = a.view_mut()
    go(v, b.view_mut())
    println("{a[0]} {b[0]}")
}
'''
VIEWS_WANT = ['view 100 100', '11 100']

# What the place is found by and nobody named ends with the assignment, not
# with the block around it (#1626).
TEMPS = '''object P {
    var i: Int
    init(i: Int) { self.i = i }
    drop { println("drop {self.i}") }
}
func value(i: Int) -> P { return P(i) }
func handle(i: Int) -> shared P { return shared P(i) }
func main() {
    var xs = [1, 2]
    xs[value(1).i] += 5
    println("after the index {xs[1]}")
    handle(7).i += 1
    println("after the place")
}
'''
TEMPS_WANT = ['drop 1', 'after the index 7', 'drop 8', 'after the place']


def one(ironc, work, job):
    name, mode, src, want, prefix = job
    base = os.path.join(work, '%s_%s' % (name, mode))
    with open(base + '.iron', 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=' + mode, base + '.iron', '-o', base + '.bin'],
                           capture_output=True, text=True, timeout=300)
        if b.returncode != 0:
            errors = [l for l in (b.stdout + b.stderr).splitlines() if 'error' in l]
            return ['%s %s: does not build: %s' % (name, mode, errors[:3])]
        p = subprocess.run([base + '.bin'], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return ['%s %s: time limit' % (name, mode)]
    got = p.stdout.splitlines()
    if p.returncode != 0:
        return ['%s %s: exit %d after %r' % (name, mode, p.returncode, got[-1:])]
    if prefix:
        got = got[:len(want)]
    if len(got) != len(want):
        return ['%s %s: %d lines, not %d' % (name, mode, len(got), len(want))]
    return ['%s %s: prints %r, not %r' % (name, mode, g, w) for g, w in zip(got, want) if g != w]


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(args[0]), args[1]
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 4
    os.makedirs(work, exist_ok=True)
    todo, count = [], 0
    for place in PLACES:
        src, want = cells(place)
        count += len(want)
        todo += [(place, mode, src, want, False) for mode in ('off', 'on', 'strict')]
    todo.append(('refers_handles', 'off', HANDLES, HANDLES_WANT, True))
    todo += [('refers_views', mode, VIEWS, VIEWS_WANT, False) for mode in ('off', 'on', 'strict')]
    todo += [('temporaries', mode, TEMPS, TEMPS_WANT, False) for mode in ('off', 'on', 'strict')]
    with ThreadPoolExecutor(jobs) as ex:
        failures = [line for r in ex.map(lambda j: one(ironc, work, j), todo) for line in r]
    for line in failures:
        print('FAIL: ' + line)
    print('compound_place_matrix %s: %d cells in 3 modes, %d programs, %d failures' % (
        'FAILED' if failures else 'OK', count, len(todo), len(failures)))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
