#!/usr/bin/env python3
"""A value is owned however deep its type is nested (#3034, #2267).

A type that holds other types by value is walked for what it owns: whether
it has a copy, a drop, a keep while it is lent, a list a closure may not
capture. A walk that gives up at some depth answers "owns nothing", and then
copy() is shallow, the value leaks and a value lent by value reads what was
freed. So a cell here is one program written twice, with 3 objects inside
each other and with --depth of them, and the two must do the same: the same
output, the same stop, the same errors, and under valgrind no block lost and
no invalid read. The set of types a walk was in keeps 24 of them in place, so
--depth is more than that.

  by     val      each object holds the next one by value
         opt      ... in an optional field
         tup      ... in a tuple
         arr      ... in an array of fixed size
         vec      ... in a bounded vector
         enu      ... in the payload of an enum

  leaf   what the innermost object holds, see LEAF

  group  own      copy(), a drop at the end of a scope, a second value for a
                  local and for a global (#2267), a list of them, take(), a
                  shared handle
         lent     a global lent by value to a function that changes the
                  innermost value
         lentre   ... that replaces the whole global
         loop     the same change under a loop over a list
         capture  a closure that names the value
         get      a method that changes what xs.get(0) gave, a copy

Usage: deep_value_types_matrix.py IRONC OUT [-j N] [--stride N] [--depth N]
           [--only TEXT] [-v]
"""
import argparse
import concurrent.futures as cf
import itertools
import os
import re
import shutil
import subprocess
import sys

SHALLOW = 3

PRELUDE = '''interface Shape { readonly func area() -> Int }
object Sq impl Shape {
    val names: [String]
    readonly func area() -> Int { return self.names.len() * 10 + 1 }
}
object Big impl Shape {
    val a: Int
    val b: Int
    val c: Int
    val d: Int
    val e: Int
    val names: [String]
    readonly func area() -> Int { return self.names.len() * 100 + self.a }
}
nocopy object Once {
    var n: Int
    var xs: [Int]
    init(r: Int) {
        self.n = r
        self.xs = [r]
    }
}
enum Pay { None, List([Int]) }
object Loud {
    val n: Int
    drop { println("drop {self.n}") }
}
func mk_shape(r: Int) -> Shape {
    if r > 50 { return Big(r, 1, 1, 1, 1, ["x{r}", "y"]) }
    return Sq(["x{r}"])
}
func mk_map(r: Int) -> Map[Int, Int] {
    var m = Map[Int, Int]()
    m.put(r, r)
    return m
}
func mk_func(r: Int) -> func(Int) -> Int {
    val s = "s{r}-a string long enough for the heap"
    return func(x: Int) -> Int { return x + r + s.len() }
}
func mk_vec(r: Int) -> [String; <=2] {
    var v: [String; <=2] = []
    v.push("s{r}-a string long enough for the heap")
    return v
}
func of_pay(p: Pay) -> Int {
    match p {
        None -> { return 0 }
        List(xs) -> { return xs[0] }
    }
}
func of_tuple(t: ([Int], Int)) -> Int {
    val (a, b) = t.copy()
    return a[0] + b
}
func of_mutex(m: Mutex[Int]) -> Int { return 1 }
'''

# The type, a value made from r, what is read of the place P, a change of P.
LEAF = {
    'list': ('[Int]', '[r, r]', '{P}[0]', '{P}[0] = 70'),
    'str': ('String', '"s{r}-a string long enough for the heap"', '{P}',
            '{P} = "t{70}-another string for the heap area"'),
    'map': ('Map[Int, Int]', 'mk_map(r)', '{P}.len()', '{P}.put(70, 1)'),
    'enum': ('Pay', 'Pay.List([r, r])', 'of_pay({P})', '{P} = Pay.List([70])'),
    'tuple': ('([Int], Int)', '([r, r], 1)', 'of_tuple({P})', '{P} = ([70], 2)'),
    'shared': ('shared Loud', 'shared Loud(r)', '{P}.n', '{P} = shared Loud(70)'),
    'func': ('func(Int) -> Int', 'mk_func(r)', '{P}(1)', '{P} = mk_func(70)'),
    'drop': ('Loud', 'Loud(r)', '{P}.n', '{P} = Loud(70)'),
    'box': ('Box[Loud]', 'Box(Loud(r))', '{P}.unwrap().n', '{P} = Box(Loud(70))'),
    'vec': ('[String; <=2]', 'mk_vec(r)', '{P}.len()', '{P} = mk_vec(70)'),
    'iface': ('Shape', 'mk_shape(r)', '{P}.area()', '{P} = mk_shape(70)'),
    # A nocopy object, changed in place and replaced.
    'once': ('Once', 'Once(r)', '{P}.xs[0]', '{P}.xs[0] = 70'),
    'oncere': ('Once', 'Once(r)', '{P}.xs[0]', '{P} = Once(70)'),
    'mutex': ('Mutex[Int]', 'Mutex(r)', 'of_mutex({P})', '{P} = Mutex(70)'),
    'num': ('Int', 'r', '{P}', '{P} = 70'),
}
NOCOPY = ('once', 'oncere', 'mutex', 'box')
BY = ('val', 'opt', 'tup', 'arr', 'vec', 'enu')

OWN = {
    'copy': '''    val x = O1(3)
    var y = x.copy()
    w1(y)
    println("{r1(x)} {r1(y)}")''',
    'scope': '''    for i in range(3) {
        val x = O1(i)
        println(r1(x))
    }''',
    'assign': '''    var x = O1(3)
    x = O1(4)
    println(r1(x))''',
    'global': '''    g = O1(4)
    println(r1(g))''',
    'list': '''    var xs = [O1(1), O1(2)]
    xs[0] = O1(5)
    var ys = xs.copy()
    w1(ys[1])
    println("{r1(xs[0])} {r1(xs[1])} {r1(ys[1])}")''',
    'take': '''    var x = O1(3)
    val y = x.take()
    println(give(y))''',
    'shared': '''    val h = shared O1(3)
    val k = h
    println("{k.k} {h.k}")''',
}
GROUP = {
    'lent': '''var g = O1(3)
func seen(x: O1) -> String {
    w1(g)
    return r1(x)
}
func main() { println(seen(g)) }
''',
    'lentre': '''var g = O1(3)
func seen(x: O1) -> String {
    g = O1(9)
    return r1(x)
}
func main() { println(seen(g)) }
''',
    'loop': '''var gs = [O1(1), O1(2)]
func main() {
    for x in gs {
        w1(gs[0])
        println(r1(x))
    }
}
''',
    'capture': '''func main() {
    var x = O1(3)
    val f = func() -> String { return r1(x) }
    println(f())
}
''',
    'get': '''func main() {
    var xs = [O1(1), O1(2)]
    xs.get(0).bump()
    println("{xs[0].k}")
}
''',
}


def own_group(leaf, by):
    # take() is a method of an object that nothing copies implicitly.
    taken = leaf in NOCOPY + ('iface',) or (leaf, by) == ('list', 'val')
    names = [n for n in OWN if (leaf not in NOCOPY or n not in ('copy', 'list'))
             and (taken or n != 'take')]
    text = 'var g = O1(3)\nfunc give(x: O1) -> String { return r1(x) }\n'
    text += ''.join(f'func use_{n}() {{\n{OWN[n]}\n}}\n' for n in names)
    return text + 'func main() {\n' + ''.join(f'    use_{n}()\n' for n in names) + '}\n'


def held(by, i):
    """The type and the value of the field that holds object i."""
    n, v = f'O{i}', f'O{i}(r)'
    return {'val': (n, v), 'opt': (n + '?', v), 'tup': (f'({n}, Int)', f'({v}, 1)'),
            'arr': (f'[{n}; 1]', f'[{v}]'), 'vec': (f'[{n}; <=1]', f'[{v}]'),
            'enu': (f'E{i}', f'E{i}.V({v})')}[by]


def program(leaf, by, group, depth):
    ty, value, read, change = LEAF[leaf]
    out = [PRELUDE]
    for i in range(depth, 0, -1):
        last = i == depth
        t, v = (ty, value) if last else held(by, i + 1)
        if by == 'enu' and not last:
            out.append(f'enum E{i + 1} {{ N, V(O{i + 1}) }}\n')
        out.append(f'object O{i} {{\n    var k: Int\n    var o: {t}\n'
                   f'    init(r: Int) {{\n        self.k = r\n        self.o = {v}\n    }}\n'
                   f'    func bump() {{ self.k = self.k + 1 }}\n}}\n')
        j = i + 1
        if last:
            r = 'return "{' + read.replace('{P}', 'x.o') + '}"'
            w = change.replace('{P}', 'x.o')
        else:
            r = {'val': f'return r{j}(x.o)',
                 'opt': f'if x.o == null {{ return "null" }}\n    return r{j}(x.o)',
                 'tup': f'val (c, q) = x.o.copy()\n    return r{j}(c)',
                 'arr': f'return r{j}(x.o[0])', 'vec': f'return r{j}(x.o[0])',
                 'enu': f'match x.o {{\n        N -> {{ return "none" }}\n'
                        f'        V(c) -> {{ return r{j}(c) }}\n    }}'}[by]
            w = {'val': f'w{j}(x.o)', 'opt': f'if x.o != null {{ w{j}(x.o) }}',
                 'tup': f'x.o = (O{j}(70), 2)', 'arr': f'w{j}(x.o[0])',
                 'vec': f'w{j}(x.o[0])', 'enu': f'x.o = E{j}.V(O{j}(70))'}[by]
        out.append(f'func r{i}(x: O{i}) -> String {{\n    {r}\n}}\n'
                   f'func w{i}(var x: O{i}) {{\n    {w}\n}}\n')
    out.append(own_group(leaf, by) if group == 'own' else GROUP[group])
    return ''.join(out)


def outcome(ironc, out, cell, depth):
    """What the program does, as text, and what is wrong with it alone."""
    leaf, by, group = cell
    d = os.path.join(out, f'{leaf}_{by}_{group}_{depth}')
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(leaf, by, group, depth))
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], cwd=d,
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'the compiler timed out', ['the compiler timed out']
    if b.returncode:
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', b.stdout + b.stderr)))
        return f'rejected {" ".join(codes)}', [] if codes else ['the build failed: ' + b.stderr[-400:]]
    try:
        v = subprocess.run(['valgrind', '-q', '--leak-check=full', '--error-exitcode=99', './p'],
                           cwd=d, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'the program timed out', ['the program timed out']
    lines = v.stdout.splitlines()
    # Taking a tuple apart copies it, and so does the match of an enum with a
    # drop in it, once for each level that is read.
    if by in ('tup', 'enu'):
        lines = [x for x in lines if not x.startswith('drop ')]
    wrong = []
    stopped = v.returncode not in (0, 99)
    if 'Invalid' in v.stderr or 'uninitialised' in v.stderr:
        wrong.append('an invalid read')
    # A program that stops leaves what it held.
    # A lock is lost when the field that holds it is assigned, at any depth (#2317).
    if 'definitely lost' in v.stderr and not stopped and leaf != 'mutex':
        wrong.append('a block is lost')
    if not wrong:
        shutil.rmtree(d)
    return f'exit {v.returncode if stopped else 0}: ' + ' | '.join(lines), wrong


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('out')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--depth', type=int, default=30)
    ap.add_argument('--only', default='')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    if not shutil.which('valgrind'):
        print('deep_value_types_matrix SKIPPED: no valgrind')
        return 0
    ironc = os.path.abspath(a.ironc)
    shutil.rmtree(a.out, ignore_errors=True)
    os.makedirs(a.out)
    cells = [c for c in itertools.product(LEAF, BY, ['own'] + list(GROUP))
             if a.only in '-'.join(c)][::a.stride]
    runs = [(c, d) for c in cells for d in (SHALLOW, a.depth)]
    with cf.ThreadPoolExecutor(a.j) as pool:
        got = dict(zip(runs, pool.map(lambda r: outcome(ironc, a.out, *r), runs)))
    bad = 0
    for c in cells:
        (shallow, wrong3), (deep, wrong) = got[(c, SHALLOW)], got[(c, a.depth)]
        # A nocopy object in a tuple cannot be taken apart (E0286).
        if c[2] == 'own' and shallow.startswith('rejected') and not (c[0] in NOCOPY and c[1] == 'tup'):
            wrong3 = wrong3 + ['the cell tests nothing: ' + shallow]
        problems = [f'{SHALLOW} deep: {w}' for w in wrong3] + [f'{a.depth} deep: {w}' for w in wrong]
        if shallow != deep:
            problems.append(f'{SHALLOW} deep: {shallow}\n    {a.depth} deep: {deep}')
        if a.v:
            print('-'.join(c), '::', shallow[:200])
        if problems:
            bad += 1
            print('FAIL', '-'.join(c))
            for p in problems:
                print('   ', p)
    print(f'{len(cells)} cells, {bad} failed')
    print('deep_value_types_matrix', 'FAILED' if bad or not cells else 'OK')
    return 1 if bad or not cells else 0


if __name__ == '__main__':
    sys.exit(main())
