#!/usr/bin/env python3
"""A view of a part of the variable of a `for` loop over interface values
keeps what it points into until the round ends (#2505, #2883).

The variable of such a loop reads its element where the element lies once
a method has changed it (#2218, #2327, #2473). A view of a String or of a
list in the variable pointed into what the element owned when the view was
made, and a build without the checker that read the view after the next change in
place read freed memory: 144 of the 144 programs of this matrix whose view
is read after the change, with the compiler before the keep. The bytes
of a StringBuilder in the variable were left without a keep by #2505: the
72 programs of the part `sb` whose view is read after the change read
freed memory until #2883.

This writes one program for every combination of

  impl    the implementor lies in the interface value (`small`), is kept
          in the column of its implementor (`large`), or is the only
          implementor of its interface (`only`)
  part    the bytes of a String (`bytes`), a view of a list of numbers
          (`ints`), a view of a list of Strings (`strs`), the bytes of a
          StringBuilder (`sb`)
  route   who changes the element: a statement of the method the round
          runs under (`self`), a method of the receiver called there
          (`selfcall`), a function the round calls (`helper`), a function
          value read out of a list (`fnvalue`)
  reach   the variable narrowed by `is`, or the binding of an arm of a
          type match (`match`)
  change  the part is assigned (`assign`), or grows: `+=` on the String,
          forty pushes to the list, twenty `push_str` on the builder
          (`grow`); for the builder also `finish()`, which gives its
          buffer to a String (`finish`)
  when    the view is read `after` the change, or only `before` it

and holds a build without the checker of each, under valgrind, to this:

  - no program makes a memory error;
  - `before`: the program runs to its end and prints what the script
    computes (the keep ends where the view is last read, so a list that
    is changed afterwards is no stop), and `check` accepts it in the
    three modes when the round reads nothing of its variable after the
    change;
  - `after`, a String: the program runs to its end, and the view reads
    the text it was made of;
  - `after`, a list: the program stops at the pin of the keep ("list
    changed while a pointer to one of its elements is in use");
  - `after`, a builder: the program stops at the pin of the keep
    ("StringBuilder changed while a for loop is reading the element it
    is in");
  - a builder that is assigned `after`: the program stops at the guard of
    the round in every layout ("a part of a value that is in use was
    released": a builder has a drop block, #2382, #2971). `before`, the
    guard of the round has ended with the last read (#2976), and only the
    binding of a match arm still stops it;
  - `after`: `--borrow-check=on` rejects the program with E0377, and a
    unchecked build either accepts it or, where the variable is a part of
    a global that code which is called changes, rejects it with E0377
    alone (#2840); the build waives that rule (`--no-borrow-check`).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--build-flag FLAG]

--stride N takes every Nth program. The whole matrix runs when the keep
of a view, the round of a loop over interface values or the pins change.
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import shutil
import subprocess
import sys

IMPLS = ['small', 'large', 'only']
PARTS = ['bytes', 'ints', 'strs', 'sb']
ROUTES = ['self', 'selfcall', 'helper', 'fnvalue']
REACH = ['is', 'match']
CHANGES = ['assign', 'grow']
WHEN = ['after', 'before']

PIN = 'list changed while a pointer to one of its elements is in use'
SB_PIN = 'StringBuilder changed while a for loop is reading the element it is in'
GUARD = 'a part of a value that is in use was released'


def stop_of(cell):
    """The panic a cell stops with, or None for one that runs to its end."""
    _, part, _, reach, change, when = cell
    # A builder has a drop block: replacing it stops at the guard of the
    # round (#2382, #2971) while the variable can still be read, and at the
    # hold of a match arm to the end of the arm.
    if part == 'sb' and change == 'assign' and (when == 'after' or reach == 'match'):
        return GUARD
    if when == 'after' and part != 'bytes':
        return SB_PIN if part == 'sb' else PIN
    return None


def name(i):
    return f'name number {i} long enough for the heap'


def program(impl, part, route, reach, change, when):
    """The source of one cell and what it prints when it runs to its end
    (None for a cell that stops)."""
    pad = pad_init = ''
    if impl == 'large':
        pad = ''.join(f'    var p{k}: Int\n' for k in range(6))
        pad_init = ''.join(f'        self.p{k} = 0\n' for k in range(6))
    if part == 'bytes':
        take = 'V.tag.bytes()'
        read = 'println(v.to_string())'
        first = name(1)
        chg = 'self.tag = name(100)' if change == 'assign' else 'self.tag += name(100)'
    elif part == 'ints':
        take = 'V.pts.view()'
        read = 'println("{v[0]}")'
        first = '1'
        chg = 'self.pts = [7, 8, 9]' if change == 'assign' else 'for k in range(40) { self.pts.push(k) }'
    elif part == 'strs':
        take = 'V.names.view()'
        read = 'println(v[0])'
        first = name(51)
        chg = ('self.names = [name(7)]' if change == 'assign'
               else 'for k in range(40) { self.names.push(name(k)) }')
    else:
        take = 'V.sb.bytes()'
        read = 'println(v.to_string())'
        first = name(1)
        chg = {'assign': 'self.sb = StringBuilder()',
               'grow': 'for k in range(20) { self.sb.push_str(name(100)) }',
               'finish': 'self.tag = self.sb.finish()'}[change]
    change_stmt = {'self': chg, 'selfcall': 'self.retag()', 'helper': 'touch()',
                   'fnvalue': 'fs[0]()'}[route]

    def body(var):
        made = 'val v = ' + take.replace('V', var)
        if when == 'after':
            return f'{made}\n{change_stmt}\n{read}'
        return f'{made}\n{read}\n{change_stmt}'

    def indent(text, n):
        return '\n'.join(' ' * n + line for line in text.split('\n'))

    if reach == 'is':
        loop = 'for x in xs {\n    if x is Dot {\n' + indent(body('x'), 8) + '\n    }\n}'
    else:
        loop = ('for x in xs {\n    match x {\n        Dot(d) -> {\n' + indent(body('d'), 12) +
                '\n        }\n        else -> {}\n    }\n}')
    in_method = route in ('self', 'selfcall')
    if part == 'sb':
        fields = '    var sb: StringBuilder\n'
        fields_init = '        self.sb = StringBuilder()\n        self.sb.push_str(name(s))\n'
    else:
        fields = '    var pts: [Int]\n    var names: [String]\n'
        fields_init = '        self.pts = [s, s + 1]\n        self.names = [name(s + 50)]\n'
    other = '' if impl == 'only' else '''object Sq impl Shape {
    var n: Int
    init(s: Int) { self.n = s }
    readonly func label() -> String { return "sq {self.n}" }
    func retag() { self.n += 1 }
    func sweep() { }
}
'''
    second = 'Dot(2)' if impl == 'only' else 'Sq(2)'
    src = f'''// #2505, {impl} {part} {route} {reach} {change} {when} (matrix.py).
func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
interface Shape {{
    readonly func label() -> String
    func retag()
    func sweep()
}}
object Dot impl Shape {{
    var tag: String
{fields}{pad}    init(s: Int) {{
        self.tag = name(s)
{fields_init}{pad_init}    }}
    readonly func label() -> String {{ return self.tag }}
    func retag() {{
        {chg}
    }}
    func sweep() {{
{indent(loop, 8) if in_method else ''}
    }}
}}
{other}var xs: [Shape] = [Dot(1), {second}]
func touch() {{ xs[0].retag() }}
var fs: [func() -> Void] = [touch]
func main() {{
{indent('xs[0].sweep()' if in_method else loop, 4)}
    println("done")
}}
'''
    if stop_of((impl, part, route, reach, change, when)):
        return src, None
    lines = [first]
    if impl == 'only':
        # The second element is a Dot as well. The change is made to the
        # first element (`xs[0]`, the receiver), so the view of the second
        # reads what the second element has.
        lines.append({'bytes': name(2), 'ints': '2', 'strs': name(52), 'sb': name(2)}[part])
    lines.append('done')
    return src, '\n'.join(lines) + '\n'


def cells():
    for c in itertools.product(IMPLS, PARTS, ROUTES, REACH, CHANGES + ['finish'], WHEN):
        if c[4] == 'finish' and c[1] != 'sb':
            continue
        yield '_'.join(c), c


def run(ironc, work, cell_name, cell, build_flag):
    src, expected = program(*cell)
    path = os.path.join(work, cell_name + '.iron')
    with open(path, 'w') as f:
        f.write(src)
    when = cell[5]
    try:
        r = subprocess.run([ironc, 'check', '--borrow-check=off', path], capture_output=True, text=True, timeout=300)
        if r.returncode != 0:
            # A view of a part of a global read after code that is called
            # changed it: E0377 on every build (#2840), and the build below
            # waives the rule.
            codes = set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr))
            if when != 'after' or codes != {'E0377'}:
                return cell_name, 'rejected without the checker:\n' + r.stdout + r.stderr
        on = subprocess.run([ironc, 'check', '--borrow-check=on', path], capture_output=True,
                            text=True, timeout=300)
        if when == 'after' and 'error[E0377]' not in on.stdout + on.stderr:
            return cell_name, 'no E0377 with the checker on:\n' + on.stdout + on.stderr
        exe = os.path.join(work, cell_name + '.bin')
        cmd = [ironc, 'build', '--no-borrow-check'] + ([build_flag] if build_flag else []) + \
            [path, '-o', exe]
        b = subprocess.run(cmd, capture_output=True, text=True, timeout=600, cwd=work)
        if b.returncode != 0 or not os.path.exists(exe):
            return cell_name, 'does not build:\n' + b.stdout + b.stderr
        v = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired as e:
        return cell_name, f'timed out: {e.cmd}'
    finally:
        for ext in ('.bin',):
            try:
                os.remove(os.path.join(work, cell_name + ext))
            except OSError:
                pass
    if re.search(r'Invalid (read|write|free)|definitely lost', v.stderr) or v.returncode == 77:
        return cell_name, 'memory error:\n' + v.stderr[:2000]
    if expected is None:
        if v.returncode == 0 or stop_of(cell) not in v.stderr:
            return cell_name, (f'not stopped by "{stop_of(cell)}" (exit {v.returncode}):\n' +
                               v.stdout + v.stderr[:2000])
        return cell_name, None
    if v.returncode != 0:
        return cell_name, f'stopped (exit {v.returncode}):\n' + v.stderr[:2000]
    if v.stdout != expected:
        return cell_name, 'printed\n' + v.stdout + 'expected\n' + expected
    return cell_name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('workdir')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--build-flag')
    args = ap.parse_args()
    todo = [(n, c) for n, c in cells() if not args.only or args.only in n]
    todo = todo[::max(args.stride, 1)]
    if args.list:
        for n, _ in todo:
            print(n)
        return 0
    if not shutil.which('valgrind'):
        print('for_round_iface_view_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(args.workdir, exist_ok=True)
    ironc = os.path.abspath(args.ironc)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(args.j, 1)) as pool:
        for cell_name, problem in pool.map(lambda nc: run(ironc, args.workdir, nc[0], nc[1], args.build_flag),
                                           todo):
            if problem:
                failed += 1
                print(f'FAIL {cell_name}: {problem}')
    if failed:
        print(f'for_round_iface_view_matrix FAILED ({failed} of {len(todo)} programs)')
        return 1
    pins = sum(1 for _, c in todo if stop_of(c) in (PIN, SB_PIN))
    guards = sum(1 for _, c in todo if stop_of(c) == GUARD)
    print(f'for_round_iface_view_matrix OK ({len(todo)} programs: {len(todo) - pins - guards} run to their end, '
          f'{pins} stop at the pin, {guards} at the guard of the round, none makes a memory error)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
