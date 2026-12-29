#!/usr/bin/env python3
"""A function given beside a view, which holds a view and writes through its
view parameter (#3185): what the function holds and how it writes, by the
way the view and the function reach the call that runs it. `apply(v, uses)`
has the verdict of `uses(v)`: E0377 on every build when the view is of what
the function holds, accepted when it is of another list.

matrix.py IRONC WORKDIR [-j N] [--stride N] [--only TEXT] [--list]

The verdict of every program is checked in the three modes. One in STRIDE is
built and run under valgrind: a rejected one (built with --no-borrow-check)
reads freed memory or stops at a pin, an accepted one runs clean."""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Kid {
    var label: String
    var nums: [Int]
    init(i: Int) {
        self.label = name(i)
        self.nums = [i, 2, 3]
    }
}
object Row {
    var kids: [Kid]
    init(i: Int) { self.kids = [Kid(i)] }
}
var g: [Row] = [Row(1)]
var o: [Row] = [Row(2)]
func wr(m: ViewMut[Kid]) { m[0].label = name(77) }
interface Writer { readonly func put(m: ViewMut[Kid]) }
object Pen impl Writer {
    var n: Int
    init() { self.n = 1 }
    readonly func put(m: ViewMut[Kid]) { m[0].label = name(self.n) }
}
val pen: Writer = Pen()
func apply(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) { f(m) }
func on(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) { apply(m, f) }
func cut(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) {
    val s = m.slice(0, 1)
    f(s)
}
func each[T](m: ViewMut[T], f: func(ViewMut[T]) -> Void) { f(m) }
func made(var p: [Row], f: func(ViewMut[Kid]) -> Void) { f(p[0].kids.view_mut()) }
func kids_mut(var p: [Row]) -> ViewMut[Kid] { return p[0].kids.view_mut() }
func same(m: ViewMut[Kid]) -> ViewMut[Kid] { return m.slice(0, 1) }
func through(m: ViewMut[Kid], h: func(ViewMut[Kid], func(ViewMut[Kid]) -> Void) -> Void,
             f: func(ViewMut[Kid]) -> Void) { h(m, f) }
object Runner {
    var n: Int
    init() { self.n = 1 }
    readonly func run(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) { f(m) }
}
interface Runs { readonly func run(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) }
object Plain impl Runs {
    var n: Int
    init() { self.n = 1 }
    readonly func run(m: ViewMut[Kid], f: func(ViewMut[Kid]) -> Void) { f(m) }
}
func pair(a: View[Kid], m: ViewMut[Kid], f: func(View[Kid], ViewMut[Kid]) -> Void) { f(a, m) }
func beside(m: ViewMut[Kid], f: func(View[Kid], ViewMut[Kid]) -> Void) { f(g[0].kids.view(), m) }
func pair_on(a: View[Kid], m: ViewMut[Kid], f: func(View[Kid], ViewMut[Kid]) -> Void) { pair(a, m, f) }
'''

BYTES = '    val b = g[0].kids[0].label.bytes()\n'
READ = '    println("{b[0]}")\n'
# What the function holds and how it writes: its body, and the functions it needs.
HOLDERS = {
    'label': (BYTES + '    m[0].label = name(77)\n' + READ, ''),
    'element': (BYTES + '    m[0] = Kid(77)\n' + READ, ''),
    'nums': ('    val b = g[0].kids[0].nums.view()\n    m[0].nums = [7]\n' + READ, ''),
    'loop': ('    for x in g[0].kids[0].nums {\n        m[0].nums = [7]\n        println("{x}")\n    }\n', ''),
    'callee': (BYTES + '    wr(m)\n' + READ, ''),
    'interface': (BYTES + '    pen.put(m)\n' + READ, ''),
    'given_on': (BYTES + '    apply(m, wr)\n' + READ, ''),
    'returned': (BYTES + '    val s = same(m)\n    s[0].label = name(77)\n' + READ, ''),
    'round': (BYTES + '    for i in range(m.len()) { m[i].label = name(77) }\n' + READ, ''),
    'argument': ('    late(g[0].kids[0].label.bytes(), m)\n',
                 'func late(b: View[UInt8], m: ViewMut[Kid]) {\n    m[0].label = name(77)\n' + READ + '}\n'),
    'one_down': ('    inner(m)\n',
                 'func inner(m: ViewMut[Kid]) {\n' + BYTES + '    m[0].label = name(77)\n' + READ + '}\n'),
}
# How the view and the function reach the call that runs it: LIST is `g` or `o`.
ROUTES = {
    'direct': 'uses(LIST[0].kids.view_mut())',
    'apply': 'apply(LIST[0].kids.view_mut(), uses)',
    'bound': 'val v = LIST[0].kids.view_mut()\n    apply(v, uses)',
    'assigned': 'var v = o[0].kids.view_mut()\n    if g.len() > 0 { v = LIST[0].kids.view_mut() }\n    apply(v, uses)',
    'returned': 'apply(kids_mut(LIST), uses)',
    'returned_twice': 'apply(same(kids_mut(LIST)), uses)',
    'handed_on': 'on(LIST[0].kids.view_mut(), uses)',
    'sliced': 'cut(LIST[0].kids.view_mut(), uses)',
    'generic': 'each[Kid](LIST[0].kids.view_mut(), uses)',
    'var_parameter': 'made(LIST, uses)',
    'function_too': 'through(LIST[0].kids.view_mut(), apply, uses)',
    'method': 'val r = Runner()\n    r.run(LIST[0].kids.view_mut(), uses)',
    'interface': 'val r: Runs = Plain()\n    r.run(LIST[0].kids.view_mut(), uses)',
    'function_val': 'val f = uses\n    apply(LIST[0].kids.view_mut(), f)',
    'lambda': 'apply(LIST[0].kids.view_mut(), func(m: ViewMut[Kid]) { uses(m) })',
}
STAGES = {'reduce': 'val ints = [1]\n    ', 'reduce_literal': '', 'reduce_returned': ''}
# Two view parameters: the function holds under one and writes through the other.
PAIRS = {
    'direct': 'uses2(g[0].kids.view(), LIST[0].kids.view_mut())',
    'pair': 'pair(g[0].kids.view(), LIST[0].kids.view_mut(), uses2)',
    'bound': 'val a = g[0].kids.view()\n    pair(a, LIST[0].kids.view_mut(), uses2)',
    'handed_on': 'pair_on(g[0].kids.view(), LIST[0].kids.view_mut(), uses2)',
    'beside': 'beside(LIST[0].kids.view_mut(), uses2)',
    'assigned': 'var a = o[0].kids.view()\n    var m = o[0].kids.view_mut()\n    if g.len() > 0 {\n'
                '        a = g[0].kids.view()\n        m = LIST[0].kids.view_mut()\n    }\n    pair(a, m, uses2)',
}
PAIR_HOLDERS = {
    'label': '    val b = a[0].label.bytes()\n    m[0].label = name(77)\n' + READ,
    'nums': '    val b = a[0].nums.view()\n    m[0].nums = [7]\n' + READ,
    'loop': '    for x in a[0].nums {\n        m[0].nums = [7]\n        println("{x}")\n    }\n',
}


def cells():
    def program(functions, body):
        return PRELUDE + functions + '//iron:borrow\nfunc main() {\n    ' + body + '\n}\n'
    for holder, (body, needs) in HOLDERS.items():
        uses = needs + 'func uses(m: ViewMut[Kid]) {\n' + body + '}\n'
        step = needs + 'func step(m: ViewMut[Kid], i: Int) -> ViewMut[Kid] {\n' + body + '    return m\n}\n'
        for xs, want in (('g', 'reject'), ('o', 'accept')):
            for route, call in ROUTES.items():
                yield f'{holder}-{route}-{xs}', want, program(uses, call.replace('LIST', xs))
            for stage, first in STAGES.items():
                on = 'ints' if first else '[1]'
                view = f'kids_mut({xs})' if stage == 'reduce_returned' else f'{xs}[0].kids.view_mut()'
                yield (f'{holder}-{stage}-{xs}', want,
                       program(step, f'{first}val r = {on}.reduce({view}, step)\n    println("{{r.len()}}")'))
    for holder, body in PAIR_HOLDERS.items():
        uses = 'func uses2(a: View[Kid], m: ViewMut[Kid]) {\n' + body + '}\n'
        for xs, want in (('g', 'reject'), ('o', 'accept')):
            for route, call in PAIRS.items():
                if route == 'assigned' and xs == 'o':
                    continue    # (either view may be of `o`)
                yield f'pair_{holder}-{route}-{xs}', want, program(uses, call.replace('LIST', xs))


def run(args, cwd=None, timeout=120):
    r = subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout + r.stderr


def check(ironc, work, name, want, text, runs):
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    for mode in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']):
        rc, out = run([ironc, 'check', path] + mode)
        codes = set(re.findall(r'error\[(E\d+)\]', out))
        if codes != ({'E0377'} if want == 'reject' else set()) or (rc != 0) != (want == 'reject'):
            return f'{name}: want {want} ({mode or "default"}), got {sorted(codes) or "accepted"} (exit {rc})\n{out}'
    if not runs:
        return None
    binary = os.path.join(work, name + '.bin')
    flag = [] if want == 'accept' else ['--no-borrow-check']
    with open(path, 'w') as f:
        f.write(text.replace('//iron:borrow\n', ''))
    rc, out = run([ironc, 'build', '--borrow-check=off'] + flag + [path, '-o', binary], cwd=work)
    if rc != 0:
        return f'{name}: does not build\n{out}'
    rc, out = run(['valgrind', '-q', '--error-exitcode=77', binary], cwd=work)
    os.remove(binary)
    invalid = re.search(r'Invalid (read|write)', out)
    if want == 'reject' and not invalid and rc not in (134, -6):
        return f'{name}: rejected, and it runs clean (exit {rc})\n{out}'
    if want == 'accept' and (invalid or rc != 0):
        return f'{name}: accepted, and it fails (exit {rc})\n{out}'
    return None


def main():
    args = sys.argv[1:]

    def option(flag, default):
        if flag not in args:
            return default
        at = args.index(flag)
        value = args[at + 1]
        del args[at:at + 2]
        return value
    jobs, stride = int(option('-j', 2)), int(option('--stride', 1))
    only = option('--only', '')
    all_cells = [c for c in cells() if only in c[0]]
    if '--list' in args:
        for name, want, _ in all_cells:
            print(want, name)
        return
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not shutil.which('valgrind'):
        print('given_view_change SKIPPED (no valgrind)')
        return
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(jobs) as pool:
        found = list(pool.map(lambda ic: check(ironc, work, *ic[1], ic[0] % stride == 0),
                              enumerate(all_cells)))
    failed = [f for f in found if f]
    for f in failed:
        print('FAIL', f)
    if failed:
        sys.exit(f'given_view_change: {len(failed)} of {len(all_cells)} cells failed')
    counts = {w: sum(c[1] == w for c in all_cells) for w in ('reject', 'accept')}
    shutil.rmtree(work, ignore_errors=True)
    print(f'given_view_change OK ({len(all_cells)} programs: {counts})')


main()
