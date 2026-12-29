#!/usr/bin/env python3
"""A `heap` or arena binding captured by a lambda, a task or a parallel
`for`, and captured again by a body inside that body (#2660, #2794).

Such a binding has the type of its value and is stored as a handle. An
environment has to hold the handle, or the cell of the handle when the
binding is a `var`. The inner body was given the address of the object
instead and kept and released it as a cell, which corrupted the heap in a
unchecked build of an accepted program; a parallel `for` and any capture of a
`val` made with `heap(in: arena)` did not compile in C.

  binding  varheap, valheap      `heap Own(1)`: owns a String, has a drop block
           vararena, valarena    `heap(in: a) Plain(1)`
  use      read                  the innermost body prints a field
           write                 it calls a mutating method (a `var` only, and
                                 not inside a parallel `for`: rejected there)
  bodies   one, two or three of
           arg     a lambda given to a function that calls it
           bound   a lambda bound to a name and called
           stage   the lambda of a list stage
           spawn   a task that is awaited
           pfor    a parallel `for`

Beside them, the programs of the issues. Each program must pass `check` in
the unchecked mode and with --borrow-check=strict, build, print what this
script computes, and run under valgrind with no memory error and no leak. The strict check may
refuse the `free x` at the end with E0375: it takes a closure bound, or a
task awaited, in a body that has ended for one that still runs (#3132).

Usage: heap_capture_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--expect-broken]
--expect-broken: for a compiler without the fix; counts the programs that
fail and fails if none is found.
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

BODIES = ('arg', 'bound', 'stage', 'spawn', 'pfor')
CHAINS = ([(a,) for a in BODIES] + list(itertools.product(BODIES, BODIES)) +
          [('arg', 'arg', 'arg'), ('bound', 'arg', 'stage'), ('stage', 'spawn', 'arg')])

PRELUDE = '''object Plain {
    var k: Int
    init(i: Int) { self.k = i }
    func set(i: Int) { self.k = i }
}
object Own {
    var k: Int
    var s: String
    init(i: Int) {
        self.k = i
        self.s = "a string long enough for the heap {i}"
    }
    func set(i: Int) {
        self.k = i
        self.s = "another string long enough for the heap {i}"
    }
    drop { println("drop {self.k}") }
}
func run(f: func() -> Void) { f() }
'''

BINDINGS = {
    'varheap': (['var x = heap Own(1)'], ['free x'], True),
    'valheap': (['val x = heap Own(1)'], ['free x'], True),
    'vararena': (['val a = Arena(4096)', 'var x = heap(in: a) Plain(1)'], [], False),
    'valarena': (['val a = Arena(4096)', 'val x = heap(in: a) Plain(1)'], [], False),
}


def nest(body, depth, inner):
    """The statements of one body around the statements `inner`."""
    inside = ['    ' + line for line in inner]
    if body == 'arg':
        return ['run(func() {'] + inside + ['})']
    if body == 'bound':
        return [f'val f{depth} = func() {{'] + inside + ['}', f'f{depth}()']
    if body == 'stage':
        return [f'val one{depth} = [1]', f'one{depth}.forEach(func(p{depth}: Int) {{'] + inside + ['})']
    if body == 'spawn':
        return [f'val t{depth} = spawn("t{depth}") {{'] + inside + ['    return 1', '}',
                f'val r{depth} = await t{depth}']
    return [f'for i{depth} in range(1) parallel {{'] + inside + ['}']


def program(binding, use, chain):
    make, end, drops = BINDINGS[binding]
    lines = ['x.set(5)'] if use == 'write' else ['println("in {x.k}")']
    value = 5 if use == 'write' else 1
    expected = [] if use == 'write' else ['in 1']
    for depth in range(len(chain), 0, -1):
        lines = nest(chain[depth - 1], depth, lines)
        if depth > 1:
            # the outer body reads the binding too, after the inner one ran
            lines.append('println("mid {x.k}")')
            expected.append(f'mid {value}')
    lines = make + lines + ['println("end {x.k}")'] + end
    expected.append(f'end {value}')
    if drops:
        expected.append(f'drop {value}')
    return PRELUDE + 'func main() {\n' + ''.join(f'    {l}\n' for l in lines) + '}\n', expected


# name: (source, printed lines, text of the stop or None)
EXTRA = {
    # the program of #2660
    'issue_stage': ('''object Holder {
    var v: [Int]
    init() { self.v = [1, 2] }
}
func apply(f: func() -> Void) { f() }
func main() {
    var o = heap Holder()
    o.v.forEach(func(p: Int) {
        apply(func() { println("{o.v.len()}") })
        println("r {p}")
    })
    println("end {o.v.len()}")
    free o
}
''', ['2', 'r 1', '2', 'r 2', 'end 2'], None),
    # its second comment: a lambda bound to a name, no list
    'issue_bound': ('''object Counter {
    var n: Int
    init(n: Int) { self.n = n }
    func set(i: Int) { self.n = i }
}
func run(f: func() -> Void) { f() }
func main() {
    var x = heap Counter(1)
    val g = func() -> Int {
        run(func() { x.set(2) })
        return x.n
    }
    println("nested capture: {g()}")
    free x
}
''', ['nested capture: 2'], None),
    # its fourth comment: the object is lent to the call the lambda is given to
    'issue_lent': ('''object ResS {
    var n: Int
    var s: String
    init(n: Int) {
        self.n = n
        self.s = "a long string for the heap number {n}"
    }
    drop { println("drop ress {self.n}") }
}
object DS {
    var d: ResS
    var k: Int
    init(n: Int) {
        self.d = ResS(n)
        self.k = 1
    }
}
func nds(x: DS, f: func() -> Void) -> Int {
    f()
    return x.k * 1000 + x.d.n
}
object W {
    var z: DS
    init(n: Int) { self.z = DS(n) }
}
func main() {
    var h = heap W(10)
    defer free h
    val v = nds(h.z, func() { val q = nds(h.z, func() { h.z.k = 5 }) })
    println("v {v}")
}
''', ['v 1010', 'drop ress 10'], None),
    # the program of #2794
    'issue_arena': ('''object Item { val n: Int }
func each(f: func(Int) -> Int) { println("{f(1)}") }
func main() {
    val a = Arena(1024)
    val p = heap(in: a) Item(3)
    each(func(x: Int) -> Int { return x + p.n })
}
''', ['4'], None),
    # a local of the outer body that hides the captured name
    'shadowed': (PRELUDE + '''func main() {
    var x = heap Own(1)
    run(func() {
        if true {
            var x = Plain(5)
            run(func() { x.set(6) })
            println("inner {x.k}")
        }
        run(func() { x.set(2) })
    })
    println("end {x.k}")
    free x
}
''', ['inner 6', 'end 2', 'drop 2'], None),
    # every turn of every thread reads through the handles
    'pfor_many': (PRELUDE + '''func sum(p: Int, s: String) {
    val x = heap Own(p)
    var y = heap Own(p + 1)
    val m = Mutex(0)
    for i in range(64) parallel {
        val g = m.lock()
        g.set(g.get() + x.k + y.k + p + s.len())
    }
    println("{m.lock().get()}")
    free x
    free y
}
func main() { sum(1, "abc") }
''', ['448', 'drop 1', 'drop 2'], None),
    # the inner body sees that the binding was freed
    'freed': (PRELUDE + '''func main() {
    var x = heap Own(1)
    val g = func() { run(func() { println("in {x.k}") }) }
    g()
    free x
    g()
}
''', ['in 1', 'drop 1'], 'stale pointer dereference'),
}


def cells():
    out = {}
    for binding in BINDINGS:
        for use in ('read', 'write'):
            for chain in CHAINS:
                if use == 'write' and (binding.startswith('val') or 'pfor' in chain):
                    continue
                src, expected = program(binding, use, chain)
                out['_'.join((binding, use) + chain)] = (src, expected, None)
    out.update(EXTRA)
    return out


def run_cell(args, root, name, cell):
    """None when the program does all it must, else what went wrong."""
    source, expected, stop = cell
    where = os.path.join(root, name)
    os.makedirs(where, exist_ok=True)
    path = os.path.join(where, name + '.iron')
    with open(path, 'w') as f:
        f.write(source)
    ironc = os.path.abspath(args.ironc)

    def call(cmd):
        return subprocess.run(cmd, cwd=where, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, errors='replace', timeout=300)
    for mode in (['--borrow-check=off'], ['--borrow-check=strict']):
        r = call([ironc, 'check'] + mode + [path])
        if '--borrow-check=off' not in mode and r.returncode != 0 and set(re.findall(r'error\[(E\d+)\]', r.stdout)) == {'E0375'}:
            continue  # #3132
        if r.returncode != 0:
            return f'check {" ".join(mode)} rejects it:\n{r.stdout}'
    exe = os.path.join(where, name)
    r = call([ironc, 'build', '--borrow-check=off', path, '-o', exe])
    if r.returncode != 0:
        return f'does not build:\n{r.stdout[-1500:]}'
    if stop:
        r = call([exe])
        lines = r.stdout.splitlines()
        if r.returncode == 0 or stop not in r.stdout or lines[:len(expected)] != expected:
            return f'rc {r.returncode}, expected a stop with {stop!r}:\n{r.stdout[-1500:]}'
        return None
    cmd = [exe]
    if not args.no_valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
               '--errors-for-leak-kinds=definite', '--log-file=vg.log', exe]
    r = call(cmd)
    if r.returncode != 0 or r.stdout.splitlines() != expected:
        log = os.path.join(where, 'vg.log')
        text = open(log, errors='replace').read() if os.path.exists(log) else ''
        return f'rc {r.returncode}, printed {r.stdout.splitlines()}, expected {expected}\n{text[:1500]}'
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    if not args.no_valgrind and not shutil.which('valgrind'):
        print('heap_capture_matrix SKIPPED: no valgrind')
        return 0
    todo = {n: c for n, c in cells().items() if args.only in n}
    root = args.keep or tempfile.mkdtemp(prefix='heap_capture_')
    bad = 0
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            jobs = {n: pool.submit(run_cell, args, root, n, c) for n, c in todo.items()}
            for n, job in jobs.items():
                why = job.result()
                if why:
                    bad += 1
                    print(f'FAIL {n}: {why}')
    finally:
        if not args.keep:
            shutil.rmtree(root, ignore_errors=True)
    if args.expect_broken:
        print(f'heap_capture_matrix: {bad} of {len(todo)} programs fail')
        return 0 if bad else 1
    if bad or not todo:
        print(f'heap_capture_matrix: {bad} of {len(todo)} programs FAILED')
        return 1
    print(f'heap_capture_matrix OK: {len(todo)} programs')
    return 0


if __name__ == '__main__':
    sys.exit(main())
