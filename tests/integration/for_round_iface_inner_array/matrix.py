#!/usr/bin/env python3
"""An inner loop over an array of fixed size or a bounded vector in the
variable of a `for` loop over interface values reads a copy that owns
what it copied (#2857).

The variable of a loop over interface values is no value of its own for
the round: it is given the element again after a method changed the
element where it lies (#2218, #2327, #2473). A loop over an array in that
variable read its elements out of the bytes of the array as they were
when the loop started, and that copy owned nothing: once code the round
runs had replaced the array in the element, the variable of the inner
loop named what the element had released, and a default build read freed
memory.

This writes one program for every combination of

  outer   what the outer loop runs over: a list of interface values
          (`list`), a list in a field of a global (`field`), an array of
          fixed size (`fixed`), a bounded vector (`bvec`)
  impl    the implementor lies in the interface value (`small`), is kept
          in the column of its implementor (`large`), or is the only
          implementor of its interface (`only`)
  inner   the array is of fixed size (`arr`) or a bounded vector (`bv`)
  elem    what the array holds: a String (`str`), a list of numbers
          (`ints`), an object that owns a String (`obj`), an object that
          owns a list (`objl`), an object with a `drop` block (`drop`),
          an interface value (`iface`), an enum with a String (`enum`),
          an array of Strings (`nest`), a shared handle (`rc`)
  route   who changes the element: a function the round calls
          (`helper`), a function value read out of a list (`fnvalue`), a
          statement of the method the round runs under (`self`), a
          method of the receiver called there (`selfcall`), an assignment
          of the whole element (`whole`)
  reach   the variable narrowed by `is`, or the binding of an arm of a
          type match (`match`)
  change  the array is assigned (`assign`) or each of its elements is
          (`each`)

and holds a default build of each, under valgrind with leak checking, to
this: no program makes a memory error or loses memory, and

  - elements that are kept by a copy or a count (`str`, `obj`, `iface`,
    `enum`, `nest`, `rc`), and every element when the change is `whole`
    (the round holds the value it started with): the program runs to its
    end and prints, for each round of the inner loop, what the array
    held when the inner loop started;
  - elements that are or own a list (`ints`, `objl`): the program stops
    at the pin of the loop ("list changed while a pointer to one of its
    elements is in use");
  - elements with a `drop` block: the program stops at a guard of the
    block (#2382, #2398) or runs to its end and prints the same (#3018:
    which of the two goes by the layout of the implementor).

With the compiler before the change 784 of the 4320 programs read freed
memory: every program with `list` or `field`, `is` and a route other
than `whole`, the 80 `drop` cells that a guard stops excepted.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--build-flag FLAG] [--classify]

--stride N takes every Nth program. --classify prints what each program
does and fails nothing. The whole matrix runs when the copy of a loop
over an array, the round of a loop over interface values or the pins
change.
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import shutil
import subprocess
import sys

OUTERS = ['list', 'field', 'fixed', 'bvec']
IMPLS = ['small', 'large', 'only']
INNERS = ['arr', 'bv']
ELEMS = ['str', 'ints', 'obj', 'objl', 'drop', 'iface', 'enum', 'nest', 'rc']
ROUTES = ['helper', 'fnvalue', 'self', 'selfcall', 'whole']
REACH = ['is', 'match']
CHANGES = ['assign', 'each']

PIN = 'list changed while a pointer to one of its elements is in use'
# The guards of an object with a `drop` block under a reader (#2382, #2398).
GUARDS = ['a part of a value that is in use was released',
          'an element that a for loop is reading was released']


def outcome(outer, impl, inner, elem, route, reach, change):
    """What a cell does: 'runs', 'pin' or 'drop' (runs, or stops at a guard
    of the `drop` block)."""
    if route == 'whole':
        # The element is replaced as a whole: the round holds the value
        # it started with until it ends (#2218).
        return 'runs'
    if elem in ('ints', 'objl'):
        # A copy would clone a buffer: the loop pins what its elements
        # own, and the change that frees a buffer stops the program.
        return 'pin'
    if elem == 'drop':
        # Guarded where the element lies, by the layout of the
        # implementor and by what the outer loop runs over: the guard
        # stops the program, or the loop reads memory it still owns
        # (an implementor kept in its column has no guard: #3018; make
        # these cells exact when that is closed).
        return 'drop'
    return 'runs'


def name(i):
    return f'name number {i} long enough for the heap'


def indent(text, n):
    return '\n'.join((' ' * n + line) if line else line for line in text.split('\n'))


ELEM = {
    # type, value made of the number N, statement that prints the variable e
    'str': ('String', 'name(N)', 'println(e)', lambda i: [name(i)]),
    'ints': ('[Int]', '[N, N + 1]', 'println("{e[0]} {e.len()}")', lambda i: [f'{i} 2']),
    'obj': ('Inner', 'Inner(N)', 'println(e.tag)', lambda i: [name(i)]),
    'objl': ('InnerL', 'InnerL(N)', 'println("{e.pts[0]} {e.pts.len()}")', lambda i: [f'{i} 2']),
    'drop': ('Res', 'Res(N)', 'println(e.tag)', lambda i: [name(i)]),
    'iface': ('Tag', 'Word(N)', 'println(e.text())', lambda i: [name(i)]),
    'enum': ('Mark', 'Mark.Text(name(N))',
             'match e {\n    Mark.Text(t) -> println(t)\n    Mark.Empty -> println("none")\n}',
             lambda i: [name(i)]),
    'nest': ('[String; 2]', '[name(N), name(N + 10)]', 'for t in e { println(t) }',
             lambda i: [name(i), name(i + 10)]),
    'rc': ('shared Cell', 'shared Cell(N)', 'println(e.tag)', lambda i: [name(i)]),
}

TYPES = '''object Inner {
    var tag: String
    init(s: Int) { self.tag = name(s) }
}
object InnerL {
    var pts: [Int]
    init(s: Int) { self.pts = [s, s + 1] }
}
object Res {
    var tag: String
    init(s: Int) { self.tag = name(s) }
    drop { dropped += 1 }
}
interface Tag {
    readonly func text() -> String
}
object Word impl Tag {
    var w: String
    init(s: Int) { self.w = name(s) }
    readonly func text() -> String { return self.w }
}
object Num impl Tag {
    var n: Int
    init(s: Int) { self.n = s }
    readonly func text() -> String { return "num {self.n}" }
}
enum Mark {
    Text(String),
    Empty,
}
object Cell {
    var tag: String
    init(s: Int) { self.tag = name(s) }
}
'''


def program(outer, impl, inner, elem, route, reach, change):
    """The source of one cell and what it prints when it runs to its end."""
    etype, make, read, shown = ELEM[elem]
    atype = f'[{etype}; 2]' if inner == 'arr' else f'[{etype}; <=4]'

    def mk(n):
        return make.replace('N', n)

    pad = pad_init = ''
    if impl == 'large':
        pad = ''.join(f'    var p{k}: Int\n' for k in range(6))
        pad_init = ''.join(f'        self.p{k} = 0\n' for k in range(6))
    if change == 'assign':
        chg = f'self.arr = [{mk("n")}, {mk("n + 1")}]'
    else:
        chg = f'self.arr[0] = {mk("n")}\nself.arr[1] = {mk("n + 1")}'
    change_stmt = {'helper': 'touch()', 'fnvalue': 'fs[0]()', 'self': '',
                   'selfcall': 'self.retag(100)', 'whole': 'replace()'}[route]
    if route == 'self':
        change_stmt = (f'self.arr = [{mk("100")}, {mk("101")}]' if change == 'assign'
                       else f'self.arr[0] = {mk("100")}\nself.arr[1] = {mk("101")}')

    def body(var):
        return f'for e in {var}.arr {{\n    {change_stmt.replace(chr(10), chr(10) + "    ")}\n{indent(read, 4)}\n}}'

    over = {'list': 'xs', 'field': 'world.xs', 'fixed': 'xs', 'bvec': 'xs'}[outer]
    if reach == 'is':
        loop = f'for x in {over} {{\n    if x is Dot {{\n' + indent(body('x'), 8) + '\n    }\n}'
    else:
        loop = (f'for x in {over} {{\n    match x {{\n        Dot(d) -> {{\n' + indent(body('d'), 12) +
                '\n        }\n        else -> {}\n    }\n}')
    in_method = route in ('self', 'selfcall')
    other = '' if impl == 'only' else '''object Sq impl Shape {
    var n: Int
    init(s: Int) { self.n = s }
    func retag(n: Int) { self.n = n }
    func sweep() { }
}
'''
    second = 'Dot(5)' if impl == 'only' else 'Sq(5)'
    decl = {'list': f'var xs: [Shape] = [Dot(1), {second}]',
            'field': f'object World {{\n    var xs: [Shape]\n    init() {{ self.xs = [Dot(1), {second}] }}\n}}\n'
                     'var world: World = World()',
            'fixed': f'var xs: [Shape; 2] = [Dot(1), {second}]',
            'bvec': f'var xs: [Shape; <=4] = [Dot(1), {second}]'}[outer]
    src = f'''// #2857, {outer} {impl} {inner} {elem} {route} {reach} {change} (matrix.py).
func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
var dropped: Int = 0
{TYPES}interface Shape {{
    func retag(n: Int)
    func sweep()
}}
object Dot impl Shape {{
    var arr: {atype}
{pad}    init(s: Int) {{
        self.arr = [{mk("s")}, {mk("s + 1")}]
{pad_init}    }}
    func retag(n: Int) {{
{indent(chg, 8)}
    }}
    func sweep() {{
{indent(loop, 8) if in_method else ''}
    }}
}}
{other}{decl}
func touch() {{ {over}[0].retag(100) }}
func replace() {{ {over}[0] = Dot(100) }}
var fs: [func() -> Void] = [touch]
func main() {{
{indent(over + '[0].sweep()' if in_method else loop, 4)}
    println("done")
}}
'''
    lines = shown(1) + shown(2)
    if impl == 'only':
        # The second element is a Dot as well, and the change is made to
        # the first element only.
        lines += shown(5) + shown(6)
    lines.append('done')
    return src, '\n'.join(lines) + '\n'


def cells():
    for c in itertools.product(OUTERS, IMPLS, INNERS, ELEMS, ROUTES, REACH, CHANGES):
        yield '_'.join(c), c


def run(ironc, work, cell_name, cell, build_flag):
    """(name, problem or None, what the program did)."""
    src, expected = program(*cell)
    path = os.path.join(work, cell_name + '.iron')
    with open(path, 'w') as f:
        f.write(src)
    exe = os.path.join(work, cell_name + '.bin')
    try:
        cmd = [ironc, 'build', '--no-borrow-check'] + ([build_flag] if build_flag else []) + \
            [path, '-o', exe]
        b = subprocess.run(cmd, capture_output=True, text=True, timeout=600, cwd=work)
        if b.returncode != 0 or not os.path.exists(exe):
            return cell_name, 'does not build:\n' + (b.stdout + b.stderr)[:3000], 'nobuild'
        v = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired as e:
        return cell_name, f'timed out: {e.cmd}', 'timeout'
    finally:
        try:
            os.remove(exe)
        except OSError:
            pass
    if re.search(r'Invalid (read|write|free)|definitely lost|uninitialised', v.stderr) or v.returncode == 77:
        return cell_name, 'memory error:\n' + v.stderr[:2000], 'memory'
    want = outcome(*cell)
    if v.returncode != 0:
        if PIN in v.stderr:
            return cell_name, None if want == 'pin' else 'stopped at the pin:\n' + v.stderr[:2000], 'stop at the pin'
        if any(g in v.stderr for g in GUARDS):
            return (cell_name, None if want == 'drop' else 'stopped at a guard:\n' + v.stderr[:2000],
                    'stop at the guard of a drop block')
        return cell_name, f'stopped (exit {v.returncode}):\n' + v.stderr[:2000], 'other stop'
    if want == 'pin':
        return cell_name, 'not stopped by the pin:\n' + v.stdout, 'runs'
    if v.stdout != expected:
        return cell_name, 'printed\n' + v.stdout + 'expected\n' + expected, 'wrong'
    return cell_name, None, 'runs'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('workdir')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--build-flag')
    ap.add_argument('--classify', action='store_true')
    args = ap.parse_args()
    todo = [(n, c) for n, c in cells() if not args.only or args.only in n]
    todo = todo[::max(args.stride, 1)]
    if args.list:
        for n, _ in todo:
            print(n)
        return 0
    if not shutil.which('valgrind'):
        print('for_round_iface_inner_array_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(args.workdir, exist_ok=True)
    ironc = os.path.abspath(args.ironc)
    failed = 0
    did = {}
    with concurrent.futures.ThreadPoolExecutor(max(args.j, 1)) as pool:
        for cell_name, problem, what in pool.map(
                lambda nc: run(ironc, args.workdir, nc[0], nc[1], args.build_flag), todo):
            did[what] = did.get(what, 0) + 1
            if args.classify:
                print(f'{cell_name}\t{what}', flush=True)
            elif problem:
                failed += 1
                print(f'FAIL {cell_name}: {problem}', flush=True)
    summary = ', '.join(f'{n} {w}' for w, n in sorted(did.items()))
    if args.classify:
        print(f'for_round_iface_inner_array_matrix: {len(todo)} programs: {summary}')
        return 0
    if failed:
        print(f'for_round_iface_inner_array_matrix FAILED ({failed} of {len(todo)} programs: {summary})')
        return 1
    print(f'for_round_iface_inner_array_matrix OK ({len(todo)} programs: {summary}, '
          'none makes a memory error)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
