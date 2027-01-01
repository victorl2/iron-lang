#!/usr/bin/env python3
"""An element of a list in columns (`layout: soa`) lent by value (#3240).

A parameter of a `nocopy` type borrows the caller's object, so the callee
reads what the object is now, whatever changes it under another name while
the call runs. A row of a list in columns has no address of its own: the
caller gathers it and lends the address of that copy, which names the row,
and each read has to go to the columns. The callee read the copy, and gave
the number as it was when the call was made.

Each program is built twice, as it is and with `, layout: soa` taken out:
the output, the end and the message where it stops must be the same. The
build with columns is run under valgrind as well: no memory error, no leak.
The checker is off, which refuses some of the programs otherwise.

  place   how the row reaches the callee: given to it, or first to a
          function that takes it by value, by `var`, by pointer, as an
          optional or as its receiver, or captured; the list in a global, in
          a field, or a parameter; a part of the element
  use     what the callee does with it around the change
          (plain_in_optional_matrix.py has these, the changes, the kinds of
          object and the ways to call)

Usage: matrix.py IRONC [--jobs N] [--only SUBSTRING] [--shard K/N]
       [--flag FLAG] [--keep DIR] [--expect-broken]
--expect-broken: for a compiler without the fix; fails if every program
does what it should.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
import plain_in_optional_matrix as shapes  # noqa: E402

LIST = 'var ms: [M, layout: soa] = [M(4), M(5)]\n'
PLACES = {
    'row': (LIST, 'ms[1]', 'CALL(ms[1])'),
    'in_field': ('object H {\n    var ms: [M, layout: soa]\n    init() { self.ms = [M(4), M(5)] }\n}\n'
                 'var h: H = H()\n', 'h.ms[1]', 'CALL(h.ms[1])'),
    'in_parameter': (LIST + 'func outer(p: [M]) { CALL(p[1]) }\n', 'ms[1]', 'outer(ms)'),
    'by_value': (LIST + 'func outer(p: M) { CALL(p) }\n', 'ms[1]', 'outer(ms[1])'),
    'by_var': (LIST + 'func outer(var p: M) { CALL(p) }\n', 'ms[1]', 'outer(ms[1])'),
    'optional': (LIST + 'func outer(p: P) {\n    WHEN(p) {\n    CALL(p)\n    }\n}\n', 'ms[1]', 'outer(ms[1])'),
    'untested': (LIST + 'func outer(p: P) { CALL(p) }\n', 'ms[1]', 'outer(ms[1])'),
    'captured': (LIST + 'func run(f: func() -> Void) { f() }\n'
                 'func outer(p: P) { run(func() { CALL(p) }) }\n', 'ms[1]', 'outer(ms[1])'),
    'receiver': (LIST, 'ms[1]', 'ms[1].pass_self()'),
    'part': ('object H {\n    var z: Int\n    var m: M\n    init(k: Int) {\n        self.z = 0\n'
             '        self.m = M(k)\n    }\n}\nvar hs: [H, layout: soa] = [H(4), H(5)]\n',
             'hs[1].m', 'CALL(hs[1].m)'),
}
shapes.PLACES.clear()
shapes.PLACES.update(PLACES)


# Written out: what the shapes above do not have.
WRITTEN = {
    # the program of the issue
    'issue': '''nocopy object M {
    var n: Int
    init(k: Int) { self.n = k }
}
var ms: [M, layout: soa] = [M(4), M(5)]
func read(v: M) {
    ms[1].n = 9
    println("{v.n}")
}
func main() { read(ms[1]) }
''',
    # an object of one Bool, whose column has odd addresses
    'one_bool': '''nocopy object B {
    var on: Bool
    init(k: Bool) { self.on = k }
}
var bs: [B, layout: soa] = [B(true), B(true), B(true)]
func read(v: B) {
    bs[1].on = false
    println("{v.on}")
}
func read_optional(v: B?) {
    if v != null {
        bs[1].on = true
        println("{v.on}")
    }
}
func main() {
    read(bs[1])
    read(bs[2])
    read_optional(bs[1])
}
''',
    # two rows at once, and one row under two names
    'two_rows': '''nocopy object M {
    var n: Int
    var s: String
    init(k: Int) {
        self.n = k
        self.s = "name number {k} long enough for the heap"
    }
    readonly func plus(o: M) -> Int { return self.n * 100 + o.n }
}
var ms: [M, layout: soa] = [M(4), M(5)]
func both(a: M, b: M) {
    ms[0].n += 1
    ms[1].n += 10
    println("{a.n} {b.n} {a.plus(b)} {a.s} {b.s}")
}
func main() {
    both(ms[0], ms[1])
    both(ms[1], ms[1])
    for i in range(2) { both(ms[i], ms[1 - i]) }
}
''',
    # the function of a built-in list method
    'list_methods': '''nocopy object M {
    var n: Int
    init(k: Int) { self.n = k }
}
var ms: [M, layout: soa] = [M(4), M(5)]
func bump() { ms[1].n += 1 }
func show(m: M) {
    bump()
    println("{m.n}")
}
func number(m: M) -> Int {
    val a = m.n * 100
    bump()
    return a + m.n
}
func add(k: Int, m: M) -> Int {
    bump()
    return k + m.n
}
func each(f: func(M) -> Void) { ms.forEach(f) }
func mapped(f: func(M) -> Int) -> [Int] { return ms.map(f) }
func summed(f: func(Int, M) -> Int) -> Int { return ms.reduce(0, f) }
func main() {
    ms.forEach(show)
    each(show)
    val a = ms.map(number)
    val b = mapped(number)
    println("{a[0]} {a[1]} {b[0]} {b[1]}")
    println("{ms.reduce(0, add)} {summed(add)}")
}
''',
    # parts of the row that are borrowed, or hold one that is, at depth
    'parts': '''nocopy object Q {
    var n: Int
    var s: String
    init(k: Int) {
        self.n = k
        self.s = "name number {k} long enough for the heap"
    }
}
object P {
    var a: Int
    var q: Q
    init(k: Int) {
        self.a = k
        self.q = Q(k)
    }
}
nocopy object M {
    var p: P
    var q: Q
    var three: [Q; 3]
    init(k: Int) {
        self.p = P(k)
        self.q = Q(k)
        self.three = [Q(k), Q(k + 1), Q(k + 2)]
    }
}
var ms: [M, layout: soa] = [M(4), M(5)]
func bump() {
    ms[1].q.n += 1
    ms[1].p.q.n += 10
    ms[1].three[2].n += 100
}
func q(v: Q) {
    bump()
    println("{v.n} {v.s}")
}
func m(v: M) {
    bump()
    println("{v.p.a} {v.p.q.n} {v.q.n} {v.three[2].n}")
    q(v.q)
    q(v.p.q)
    q(v.three[2])
}
func main() {
    q(ms[1].q)
    q(ms[1].p.q)
    q(ms[1].three[2])
    m(ms[1])
}
''',
    # generic objects and functions, a row whose first member is of a type
    # that has columns too, recursion, a local list and the variable of a loop
    'generic': '''nocopy object Q {
    var n: Int
    init(k: Int) { self.n = k }
}
nocopy object M {
    var q: Q
    var n: Int
    init(k: Int) {
        self.q = Q(k)
        self.n = k
    }
}
nocopy object G[T] {
    var v: T
    var n: Int
    init(v: T, k: Int) {
        self.v = v
        self.n = k
    }
}
interface Num { readonly func num() -> Int }
nocopy object N impl Num {
    var n: Int
    init(k: Int) { self.n = k }
    readonly func num() -> Int { return self.n }
}
var qs: [Q, layout: soa] = [Q(1), Q(2)]
var ms: [M, layout: soa] = [M(4), M(5)]
var gs: [G[Int], layout: soa] = [G(4, 4), G(5, 5)]
var ns: [N, layout: soa] = [N(4), N(5)]
func bump() {
    qs[1].n += 1
    ms[1].q.n += 10
    ms[1].n += 100
    gs[1].n += 1000
    gs[1].v += 1
    ns[1].n += 7
}
func one(v: Q) {
    bump()
    println("{v.n}")
}
func two(v: M) {
    one(v.q)
    bump()
    println("{v.q.n} {v.n}")
}
func g(v: G[Int]) {
    bump()
    println("{v.v} {v.n}")
}
func h[T](v: G[T]) {
    bump()
    println("{v.v} {v.n}")
}
func k[T: Num](v: T) {
    bump()
    println("{v.num()}")
}
func same(a: M, b: M) -> Bool {
    bump()
    return a.n == b.n
}
func deep(v: M, d: Int) -> Int {
    bump()
    if d == 0 { return v.n }
    return v.n + deep(v, d - 1) + v.n
}
func pick(v: M) -> Int {
    bump()
    val (a, b) = (v.n, v.q.n)
    bump()
    return a * 1000 + b * 10 + v.n
}
func main() {
    one(qs[1])
    one(ms[1].q)
    two(ms[1])
    g(gs[1])
    h(gs[1])
    k(ns[1])
    println("{same(ms[1], ms[1])} {deep(ms[1], 5)} {pick(ms[1])}")
    val f = func(v: M) -> Int {
        bump()
        return v.n
    }
    println("{f(ms[1])}")
    pfor()
}
func pfor() {
    var local: [M, layout: soa] = [M(1), M(2)]
    println("{twice(local[1], func() { bump() })}")
    for m in local { println("{twice(m, func() { bump() })}") }
}
func twice(v: M, f: func() -> Void) -> Int {
    f()
    return v.n * 2
}
''',
}

# The object and the functions that borrow it are a library's, the list in
# columns is the program's: two builds (plain_in_optional_matrix.library).
USER = '''var ms: [M, layout: soa] = [M(4), M(5)]
func set(k: Int) {
    ms[1].n = k
    ms[1].s = "name number {k} long enough for the heap"
}
func mine(v: M?) {
    if v != null {
        set(9)
        show(v)
    }
}
func main() {
    read(ms[1], func() { set(8) })
    through(ms[1], mine)
    read(null, func() { set(7) })
    read(M(3), func() { set(7) })
}
'''


def cells():
    seen = set()

    def add(*c):
        if c not in seen:
            seen.add(c)
            return [c]
        return []
    for name in WRITTEN:
        yield (name,)
    for place in PLACES:
        for change in ('number', 'method', 'replace'):
            yield from add(place, 'both', change, 'owning', 'function', False)
        for use in ('on_plain', 'on_optional', 'method', 'lambda', 'task', 'converted'):
            yield from add(place, use, 'number', 'owning', 'function', False)
        yield from add(place, 'both', 'number', 'owning', 'function', True)
        yield from add(place, 'lambda', 'number', 'number', 'function', True)
    for use in shapes.USES:
        for change in ('number', 'replace'):
            for optional in (False, True):
                yield from add('row', use, change, 'owning', 'function', optional)
    for kind in shapes.KINDS:
        for use in ('both', 'lambda', 'task'):
            for change in shapes.CHANGES:
                yield from add('row', use, change, kind, 'function', False)
    for way in shapes.WAYS:
        for use in ('both', 'loop', 'lambda'):
            for optional in (False, True):
                yield from add('row', use, 'number', 'owning', way, optional)


def source(cell):
    return WRITTEN[cell[0]] if len(cell) == 1 else shapes.program(*cell)


def run(ironc, flags, work, name, text, valgrind):
    """(end, output, message) of the program, or ('refused', the codes)."""
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    exe = path[:-5]
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe] + flags, cwd=work,
                       capture_output=True, text=True, timeout=600)
    if b.returncode != 0:
        said = b.stdout + b.stderr
        codes = sorted({w[6:11] for w in said.split() if w.startswith('error[E')})
        if not codes:
            return ('the C does not compile', said[-1500:], ''), None
        return ('refused', ' '.join(codes), ''), None
    r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
    message = next((line for line in r.stderr.splitlines() if line.startswith('iron: ')), '')
    result = (r.returncode, r.stdout, message)
    memory = None
    if valgrind:
        v = subprocess.run([valgrind, '-q', '--error-exitcode=99', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', '--show-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=600)
        if v.returncode == 99 or 'Invalid ' in v.stderr or 'uninitialised' in v.stderr:
            memory = v.stderr[:1500]
    os.unlink(exe)
    return result, memory


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--shard', default='1/1')
    ap.add_argument('--flag', action='append', default=[])
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    k, n = map(int, args.shard.split('/'))
    valgrind = shutil.which('valgrind')
    work = args.keep or tempfile.mkdtemp(prefix='columns_lent_')
    os.makedirs(work, exist_ok=True)

    def one(cell):
        name = '_'.join(map(str, cell))
        text = source(cell)
        if text is None:
            return name, 'unwritten', ''
        if ', layout: soa' not in text:
            return name, 'bad', 'no list in columns in this program'
        columns, memory = run(ironc, args.flag, work, name + '_columns', text, valgrind)
        rows, _ = run(ironc, args.flag, work, name + '_rows', text.replace(', layout: soa', ''), None)
        if columns != rows:
            return name, 'bad', f'in columns: {columns}\n  in rows:    {rows}'
        if memory:
            return name, 'bad', memory
        if columns[0] == 'the C does not compile':
            return name, 'bad', columns[1]
        return name, 'refused' if columns[0] == 'refused' else 'stopped' if columns[0] else 'ran', ''

    todo = [c for i, c in enumerate(cells()) if i % n == k - 1 and args.only in '_'.join(map(str, c))]
    count = {'ran': 0, 'stopped': 0, 'refused': 0, 'unwritten': 0, 'bad': 0}
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for name, state, text in pool.map(one, todo):
                count[state] += 1
                if state == 'bad':
                    print(f'BAD {name}\n  {text}', flush=True)
        if k == 1 and args.only in 'library':
            shapes.USER = USER
            problem = shapes.library(ironc, work, valgrind)
            count['bad' if problem else 'ran'] += 1
            if problem:
                print(f'BAD library\n  {problem}', flush=True)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
    said = ', '.join(f'{v} {s}' for s, v in count.items())
    if args.expect_broken:
        print(f'columns_lent matrix: {said}')
        return 0 if count['bad'] else 1
    if count['bad'] or not count['ran']:
        print(f'columns_lent matrix FAILED: {said}')
        return 1
    print(f'columns_lent matrix OK: {said}{"" if valgrind else ", without valgrind"}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
