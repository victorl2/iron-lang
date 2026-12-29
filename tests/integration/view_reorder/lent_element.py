#!/usr/bin/env python3
"""An element that is given to a call through a view, while the call reverses
or sorts the list (#3081).

A call has no list to pin for `show(v[0], turn)`, so the change is an error of
every build: the call would read another element than the one it was given.
The view itself goes on. A cell is a list, the way the element is given, and
whether the view is a local or a parameter of the function that makes the
call. One that is accepted is run and has to print what stands beside it.

Usage: lent_element.py IRONC [--jobs N] [--only TEXT]
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''object In {
    var name: String
    init(name: String) { self.name = name }
}
KIND object P {
    var tag: String
    var n: Int
    var inn: In
    var two: [In; 2]
    var items: [In]
    init(tag: String, n: Int) {
        self.tag = tag
        self.n = n
        self.inn = In(tag)
        self.two = [In(tag), In("z")]
        self.items = [In(tag), In("z")]
    }
    func say(f: func() -> Void) {
        f()
        println(self.tag)
    }
    readonly func name(k: Int) -> String { return self.tag }
}
var ps: LIST = [P("first", 1), P("second", 2)]
var ns: NUMBERS = [3, 1, 2]
func turn() { ps.reverse() }
func order() { ns.sort() }
func turned() -> Int {
    ps.reverse()
    return 1
}
func quiet() { }
func by_pointer(p: *P, f: func() -> Void) {
    f()
    println(p.tag)
}
func by_var(var p: P, f: func() -> Void) {
    f()
    println(p.tag)
}
func by_value(p: P, f: func() -> Void) {
    f()
    println(p.tag)
}
func part(p: *In, f: func() -> Void) {
    f()
    println(p.name)
}
func text(s: String, f: func() -> Void) {
    f()
    println(s)
}
func number(n: Int, f: func() -> Void) {
    f()
    println("{n}")
}
func add(var n: Int, f: func() -> Void) {
    f()
    n += 10
}
func pointer_later(p: *P, k: Int) { println(p.tag) }
func var_later(var p: P, k: Int) { println(p.tag) }
func pointer_last(k: Int, p: *P) { println(p.tag) }
'''

LISTS = {
    'list': ('', '[P]', '[Int]'),
    'fixed': ('', '[P; 2]', '[Int; 3]'),
    'bounded': ('', '[P; <=4]', '[Int; <=4]'),
    'nocopy': ('nocopy', '[P]', '[Int]'),
}

# The call, and what it prints; None: in error for a list and an array of
# fixed size, and what a bounded vector prints then. The last: other text for
# an element that is never copied.
USES = {
    'pointer': ('by_pointer(v[0], turn)', None, 'second'),
    'var': ('by_var(v[0], turn)', None, 'second'),
    'lambda': ('by_pointer(v[0], func() { ps.reverse() })', None, 'second'),
    'field': ('part(v[0].inn, turn)', None, 'second'),
    'array_in_it': ('part(v[0].two[0], turn)', None, 'second'),
    'receiver': ('v[0].say(turn)', None, 'second'),
    'number_var': ('add(v[0].n, turn)\n    println("{ps[0].n} {ps[1].n}")', None, '12 1'),
    'numbers': ('var w = ns.view_mut()\n    add(w[0], order)\n'
                '    println("{ns[0]} {ns[1]} {ns[2]}")', None, '11 2 3'),
    'later': ('pointer_later(v[0], turned())', None, 'second'),
    'var_later': ('var_later(v[0], turned())', None, 'second'),
    # The call has a value of its own, or what it was given goes along.
    'value': ('by_value(v[0], turn)', 'first', 'first'),
    'readonly': ('println(v[0].name(turned()))', 'first', 'first'),
    'text': ('text(v[0].tag, turn)', 'first', 'first'),
    'number': ('number(v[0].n, turn)', '1', '1'),
    'list_in_it': ('part(v[0].items[0], turn)', 'first', 'first'),
    # Nothing changes while the call has the element.
    'quiet': ('by_pointer(v[0], quiet)', 'first', 'first'),
    'before': ('turn()\n    by_pointer(v[0], quiet)', 'second', 'second'),
    'argument_before': ('pointer_last(turned(), v[0])', 'second', 'second'),
}
LENT_WHERE_IT_IS = {'value', 'readonly'}

ROUTES = {
    'local': 'func main() {\n    var v = ps.view_mut()\n    USE\n}\n',
    'parameter': 'func go(var v: ViewMut[P]) {\n    USE\n}\n'
                 'func main() {\n    var w = ps.view_mut()\n    go(w)\n}\n',
}


def cells():
    for lk, (kind, ty, numbers) in LISTS.items():
        for uk, (use, want, bounded) in USES.items():
            if lk == 'bounded':
                want = bounded
            elif lk == 'nocopy' and uk in LENT_WHERE_IT_IS:
                want = None
            for rk, route in ROUTES.items():
                text = PRELUDE.replace('KIND ', kind + ' ' if kind else '').replace('LIST', ty)\
                    .replace('NUMBERS', numbers)
                yield f'{lk}/{uk}/{rk}', text + route.replace('USE', use), want


# Elements of a bounded vector that is accepted and stopped (#3160): a pointer
# that is read once its element has moved, and an array in the element, whose
# address the call has pinned.
STALE = 'stale pointer dereference'
MOVED = 'an element moved in its bounded vector while a call that uses it is running'
STOPS = {
    'bounded/pointer/local': STALE,
    'bounded/lambda/local': STALE,
    'bounded/field/local': STALE,
    'bounded/array_in_it/local': MOVED,
    'bounded/array_in_it/parameter': MOVED,
}


def run_cell(ironc, work, cell):
    key, text, want = cell
    path = os.path.join(work, key.replace('/', '_') + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    env = dict(os.environ, IRON_OFFLINE='1')
    for mode in ([], ['--borrow-check=on'], ['--borrow-check=strict']):
        p = subprocess.run([ironc, 'check', *mode, path], cwd=work, env=env, text=True,
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT)
        codes = set(re.findall(r'error\[(E\d+)\]', p.stdout))
        if codes != (set() if want else {'E0377'}) or (want and p.returncode):
            return key, f'{mode or "default"}: expected {"no error" if want else "E0377"}\n{p.stdout}'
    if not want:
        return key, None
    binary = path[:-5] + '.bin'
    p = subprocess.run([ironc, 'build', path, '-o', binary], cwd=work, env=env, text=True,
                       stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if p.returncode:
        return key, 'does not build:\n' + p.stdout
    p = subprocess.run([binary], cwd=work, stdin=subprocess.DEVNULL, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    os.unlink(binary)
    if key in STOPS:
        stopped = p.returncode != 0 and p.stdout.startswith('iron: ' + STOPS[key])
        return key, None if stopped else f'exit {p.returncode}, printed {p.stdout!r}, expected a stop'
    if p.returncode or p.stdout.strip() != want:
        return key, f'exit {p.returncode}, printed {p.stdout!r}, expected {want!r}'
    return key, None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {'--jobs': '4', '--only': ''}
    rest = argv[2:]
    while rest:
        a = rest.pop(0)
        if a not in opt:
            sys.exit('unknown argument: ' + a)
        opt[a] = rest.pop(0)
    todo = [c for c in cells() if opt['--only'] in c[0]]
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt['--jobs'])) as pool:
        for key, why in pool.map(lambda c: run_cell(ironc, work, c), todo):
            if why:
                bad += 1
                print(f'FAIL {key}: {why}')
    refused = sum(not c[2] for c in todo)
    print(f'view_lent_element: {len(todo)} programs, {refused} refused, {bad} failed')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
