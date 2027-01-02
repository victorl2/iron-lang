#!/usr/bin/env python3
"""A part of a `for` variable that the vector in the list no longer has (#2361).

The variable of `for x in xs` is the bytes of the element when the round
started. An operation that is given `x.shapes[1]`, and a match on it, keep the
place in the list for as long as they last, and read that place again to name
it. Where the round made the bounded vector shorter in the list, the index was
checked against the length there now, and the program stopped with "bounded
vector access out of bounds" although the variable has the element.

This writes one program for every combination of

  layout   what the element of the list is and how the part is reached: the
           vector itself, a field, a vector in a vector, a vector in an array
           of fixed size, a field of an element of the vector, a list in an
           element of the vector; the last step as an index or as a `get`
  kind     what the part is: an interface value (small, large, that owns a
           list, `nocopy`, with a `drop` block), an optional one, an object
           that holds one, an enum whose copy is not a count
  use      a method, an argument, an argument of a function that changes the
           list again, a match, a match whose arm changes the list again,
           the same after an earlier use
  change   the vector is replaced by a shorter one, cleared, or the element
           around it is replaced

builds each without the borrow checker, by turns optimized and not, and runs
it under valgrind (without valgrind: runs it). Each prints what the variable
had and makes no memory error; the one exception is a list inside the element,
whose buffer the round has pinned (a list of enums is copied for the round): a
change that frees it stops with the panic
of that pin. A part that the variable itself does not have still stops, an
index that is computed runs once, and a program with no change is the same.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--shard I/N] [--expect-stops]

--expect-stops is for a compiler from before the change: the stops are counted.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func size() -> Int }
object Small impl Shape {
    var tag: String
    init(s: String) { self.tag = s }
    readonly func size() -> Int { return self.tag.len() }
}
object Large impl Shape {
    var tag: String
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    init(s: String) { self.tag = s  self.a = 1  self.b = 2  self.c = 3  self.d = 4  self.e = 5 }
    readonly func size() -> Int { return self.tag.len() }
}
object Listed impl Shape {
    var tags: [String]
    init(s: String) { self.tags = [s] }
    readonly func size() -> Int { return self.tags[0].len() }
}
nocopy object Single impl Shape {
    var tags: [String]
    init(s: String) { self.tags = [s] }
    readonly func size() -> Int { return self.tags[0].len() }
}
object Dropped impl Shape {
    var tag: String
    init(s: String) { self.tag = s }
    drop { println("drop") }
    readonly func size() -> Int { return self.tag.len() }
}
object Cell {
    var shape: Shape
    init(s: String) { self.shape = Listed(s) }
    readonly func size() -> Int { return self.shape.size() }
}
enum Tree { Leaf, Node(String, Tree) }
enum Hold { Empty, Has(Shape) }
func size_of(s: Shape) -> Int { return s.size() }
func cell_size(s: Cell) -> Int { return s.size() }
func maybe_size(s: Shape?) -> Int {
    if s != null { return s.size() }
    return 0
}
func tree_size(t: Tree) -> Int {
    match t {
        Leaf -> { return 0 }
        Node(s, r) -> { return s.len() }
    }
}
func hold_size(t: Hold) -> Int {
    match t {
        Empty -> { return 0 }
        Has(s) -> { return s.size() }
    }
}
'''

# kind: type, a value of it from a String, the function that reads it, the
# pattern of a match and what its arm reads (or None).
KINDS = {c.lower(): ('Shape', c + '(%s)', 'size_of', c + '(c)', 'c.size()')
         for c in ('Small', 'Large', 'Listed', 'Single', 'Dropped')}
KINDS.update({
    'optional': ('Shape?', 'Small(%s)', 'maybe_size', None, None),
    'cell': ('Cell', 'Cell(%s)', 'cell_size', None, None),
    'tree': ('Tree', 'Tree.Node(%s, Tree.Leaf)', 'tree_size', 'Node(s, r)', 's.len()'),
    'hold': ('Hold', 'Hold.Has(Small(%s))', 'hold_size', 'Has(s)', 's.size()'),
})


def layouts(kind):
    """layout: declarations, element type, element, part, {change: statements on L}"""
    t, make, *_ = KINDS[kind]
    two = '[%s, %s]' % (make % 'name(i)', make % 'name(i + 1000)')
    one = '[%s]' % (make % 'name(7)')
    row = ('object Row {\n    var v: [%s; <=3]\n    init(i: Int, short: Bool) {\n'
           '        if short { self.v = %s } else { self.v = %s }\n    }\n}\n' % (t, one, two))
    out = {
        'field': (row, 'Row', 'Row(i, false)', 'x.v[1]',
                  {'short': 'L.v = ' + one, 'clear': 'L.v.clear()', 'whole': 'L = Row(7, true)'}),
        'itself': ('', '[%s; <=3]' % t, two, 'x[1]', {'short': 'L = ' + one, 'clear': 'L.clear()'}),
        'nested': (row + 'object Vec {\n    var rows: [Row; <=3]\n'
                   '    init(i: Int) { self.rows = [Row(i, false), Row(i, false)] }\n}\n',
                   'Vec', 'Vec(i)', 'x.rows[1].v[1]',
                   {'inner': 'L.rows[1].v = ' + one, 'outer': 'L.rows = [Row(7, false)]',
                    'both': 'if L.rows.len() > 1 { L.rows[1].v.clear() }\n        L.rows = [Row(7, true)]'}),
        'fixed': ('object Vec {\n    var f: [[%s; <=3]; 2]\n    init(i: Int) { self.f = [%s, %s] }\n}\n'
                  % (t, two, two), 'Vec', 'Vec(i)', 'x.f[1][1]', {'short': 'L.f[1] = ' + one}),
        'inside': ('object In {\n    var p: %s\n    init(s: String) { self.p = %s }\n}\n'
                   'object Vec {\n    var v: [In; <=3]\n'
                   '    init(i: Int) { self.v = [In(name(i)), In(name(i + 1000))] }\n}\n' % (t, make % 's'),
                   'Vec', 'Vec(i)', 'x.v[1].p', {'short': 'L.v = [In(name(7))]', 'clear': 'L.v.clear()'}),
        'list': ('object Row {\n    var l: [%s]\n    init(i: Int) { self.l = %s }\n}\n'
                 'object Vec {\n    var rows: [Row; <=3]\n    init(i: Int) { self.rows = [Row(i), Row(i)] }\n}\n'
                 % (t, two), 'Vec', 'Vec(i)', 'x.rows[1].l[1]', {'outer': 'L.rows = [Row(7)]'}),
    }
    if kind == 'optional':
        del out['list']     # (a list of optional interface values is another subject)
    return out


def uses(kind):
    t, _, fn, pattern, arm = KINDS[kind]
    out = {'argument': 'println("r {%s(P)}")' % fn,
           'argument_again': 'println("r {late(P, i)}")',
           'after': 'println("r {%s(P)}")\n            self.again(i)\n            println("r {%s(P)}")' % (fn, fn)}
    if kind not in ('optional', 'tree', 'hold'):
        out['method'] = 'println("r {P.size()}")'
    if pattern:
        m = 'match P {\n                %s -> {\n                    %%sprintln("r {%s}")\n                }\n' \
            '                else -> {}\n            }' % (pattern, arm)
        if kind in ('tree', 'hold'):
            m = m.replace('else -> {}', 'Leaf -> {}' if kind == 'tree' else 'Empty -> {}')
        out['match'] = m % ''
        out['match_again'] = m % 'self.again(i)\n                    '
    return out


def program(kind, decls, elem, value, use, change):
    t, _, fn = KINDS[kind][:3]
    return PRELUDE + decls + '''func late(s: %s, i: Int) -> Int {
    store.again(i)
    return %s(s)
}
object Store {
    var xs: [%s]
    var n: Int
    var hook: func(Int) -> Void
    init() {
        self.xs = []
        self.n = 0
        self.hook = func(i: Int) {}
    }
    func again(i: Int) { self.hook(i) }
    func next() -> Int {
        self.n = self.n + 1
        return 1
    }
    func run() {
        var i = 0
        for x in self.xs {
            self.hook(i)
            %s
            i = i + 1
        }
    }
}
var store = Store()
func change(i: Int) {
    if i >= 0 {
        %s
    }
}
func main() {
    for i in range(2) { store.xs.push(%s) }
    store.hook = change
    store.run()
    println("done {store.n}")
}
''' % (t, fn, elem, use, change, value)


PIN = 'list changed while a pointer to one of its elements is in use'
BOUNDS = ('bounded vector access out of bounds', 'index out of bounds')


def by_get(part):
    """The last index of `part` written as a `get`."""
    return re.sub(r'\[1\](\.p)?$', r'.get(1)\1', part)


def cases():
    """name, source, lines printed beside "drop", the panic it stops with or None"""
    out = []
    for kind in KINDS:
        for layout, (decls, elem, value, part, changes) in layouts(kind).items():
            for use, stmt in uses(kind).items():
                for k, (change, c) in enumerate(changes.items()):
                    c = re.sub(r'\bL\b', 'store.xs[i]', c)
                    reads = ['r 41'] * (4 if use == 'after' else 2)
                    for read, at in (('index', part), ('get', by_get(part))):
                        if read == 'get' and k > 0:
                            continue
                        src = program(kind, decls, elem, value, stmt.replace('P', at), c)
                        out.append(('_'.join((layout, kind, use, change, read)), src, reads + ['done 0'],
                                    PIN if layout == 'list' and kind != 'tree' else None))
    # An index that is computed runs once for each use, also for the keep.
    for kind in KINDS:
        for layout, part in (('field', 'x.v[self.next()]'), ('nested', 'x.rows[self.next()].v[1]'),
                             ('nested', 'x.rows[1].v[self.next()]'), ('field', 'x.v.get(self.next())')):
            decls, elem, value, _, changes = layouts(kind)[layout]
            short = re.sub(r'\bL\b', 'store.xs[i]', changes['short' if layout == 'field' else 'outer'])
            for use in ('argument', 'method', 'match', 'match_again'):
                if use not in uses(kind):
                    continue
                at = 'inner' if part.startswith('x.rows[self') else 'get' if '.get' in part else 'last'
                out.append(('_'.join(('index_once', layout, at, kind, use)),
                            program(kind, decls, elem, value, uses(kind)[use].replace('P', part), short),
                            ['r 41', 'r 41', 'done 2'], None))
    for kind in ('small', 'large', 'cell', 'hold'):
        decls, elem, value, _, changes = layouts(kind)['field']
        fn = KINDS[kind][2]
        short = changes['short'].replace('L.', 'store.xs[i].')
        out.append(('past_the_variable_' + kind, program(kind, decls, elem, value,
                    'println("r {%s(x.v[2])}")' % fn, short), [], BOUNDS))
        out.append(('unchanged_' + kind, program(kind, decls, elem, value,
                    'println("r {%s(x.v[1])}")' % fn, 'println("as it was")'),
                    ['as it was', 'r 41'] * 2 + ['done 0'], None))
    return out


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        sys.exit(__doc__)
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 2
    only = args[args.index('--only') + 1] if '--only' in args else ''
    old = '--expect-stops' in args
    os.makedirs(work, exist_ok=True)
    valgrind = shutil.which('valgrind')
    shard, shards = map(int, args[args.index('--shard') + 1].split('/')) if '--shard' in args else (0, 1)
    todo = [(n, c) for n, c in enumerate(cases()) if only in c[0] and n % shards == shard]

    def run(item):
        n, (name, src, want, panic) = item
        path = os.path.join(work, name + '.iron')
        binary = os.path.join(work, name + ('.exe' if os.name == 'nt' else '.bin'))
        with open(path, 'w') as f:
            f.write(src)
        flags = ['--borrow-check=off', '--dev'] + (['--no-optimize'] if n % 3 == 2 else [])
        b = subprocess.run([ironc, 'build', *flags, path, '-o', binary], cwd=work, capture_output=True, text=True)
        if b.returncode != 0:
            return name, 'does not build: ' + (b.stdout + b.stderr)[-600:]
        cmd = ([valgrind, '-q', '--error-exitcode=77', '--leak-check=full',
                '--errors-for-leak-kinds=definite'] if valgrind else []) + [binary]
        try:
            r = subprocess.run(cmd, cwd=work, capture_output=True, text=True, timeout=120)
        except subprocess.TimeoutExpired:
            return name, 'does not end'
        os.remove(binary)
        # (a program that stops has not freed what it has)
        errors = ('Invalid', 'uninitialised') + (() if r.returncode in (134, -6) else ('lost',))
        if any(re.search(r'^==\d+== .*' + e, r.stderr, re.M) for e in errors):
            return name, 'memory error: ' + r.stderr[:900]
        if panic is not None:
            panics = panic if isinstance(panic, tuple) else (panic,)
            if r.returncode in (0, 77) or not any('iron: ' + p in r.stderr for p in panics):
                return name, 'does not stop as it should: %d %s%s' % (r.returncode, r.stdout, r.stderr[:300])
            return name, None
        got = [ln for ln in r.stdout.split('\n') if ln and ln != 'drop']
        if r.returncode != 0 or got != want:
            stop = next((ln for ln in r.stderr.splitlines() if ln.startswith('iron: ')), '')
            return name, 'exit %d %s, printed %r, not %r' % (r.returncode, stop, got, want)
        os.remove(path)
        return name, None

    bad = 0
    with ThreadPoolExecutor(jobs) as pool:
        for name, problem in pool.map(run, todo):
            if problem:
                bad += 1
                if not old:
                    print('FAIL %s: %s' % (name, problem))
                elif not any(b in problem for b in BOUNDS):
                    print('OTHER %s: %s' % (name, problem))
    print('%d programs, %d %s' % (len(todo), bad, 'stop or differ' if old else 'failed'))
    if not todo or (bad and not old):
        sys.exit(1)


if __name__ == '__main__':
    main()
