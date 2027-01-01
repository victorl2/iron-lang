#!/usr/bin/env python3
"""The check of an index runs before every access it covers (#2958).

A read of `l[i]` whose check was left out, because an earlier read of
`l[i]` has one, relies on that check having run. The value of the earlier
read may be written out where it is used, and its check goes with it: past
the later read it left a program that read outside the list, and beside it
in one C expression an order that C does not give.

The cells: the first read, by the later read, by what holds the elements,
by the place of the code; and assignments that read what they write. Every
cell is a function of its own; the ones of one holder are one program,
which is given the number of a cell (-1: all of them) and an index.
  - With an index past the end, a cell stops with "out of bounds" at
    the line of the first read.
  - With an index in range, it prints what is expected.
  - No line of the generated C checks an index and uses the same index
    unchecked beside it. (What clang does with such a line is no proof.)

  matrix.py IRONC WORKDIR [-j N]
"""
import os
import re
import resource
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object In {
    var n: Int
    init(n: Int) { self.n = n }
}
object S {
    var n: Int
    var k: Int
    var s: String
    var xs: [Int]
    var q: In
    init(n: Int) {
        self.n = n
        self.k = 6
        self.s = "s{n}"
        self.xs = [n, 20]
        self.q = In(n + 40)
    }
}
object Shelf {
    var l: [S]
    init() { self.l = [S(1), S(2), S(3)] }
}
func three() -> [S] { return [S(1), S(2), S(3)] }
func call(f: func() -> Void) { f() }
func num(late: Bool, early: Int) { println("{late} {early}") }
func text(late: Bool, early: String) { println("{late} {early}") }
'''

# name: (the declaration, the elements)
HOLDERS = {
    'list': ('var l: [S] = [S(1), S(2), S(3)]', 'l'),
    'grown': ('var l: [S] = []\n    for z in range(3) { l.push(S(z + 1)) }', 'l'),
    'columns': ('var l: [S, layout: soa] = [S(1), S(2), S(3)]', 'l'),
    'fixed': ('var l: [S; 3] = [S(1), S(2), S(3)]', 'l'),
    'bounded': ('var l: [S; <=4] = [S(1), S(2), S(3)]', 'l'),
    'field': ('var sh = Shelf()', 'sh.l'),
    'nested': ('var ll: [[S]] = [[S(1), S(2), S(3)]]', 'll[0]'),
    'param': (None, 'l'),
    'var_param': (None, 'l'),
}
# (name, the first read of element 1, its printer, what it prints)
EARLY = [
    ('number', '@.n', 'num', '2'),
    ('sum', '@.n + 1', 'num', '3'),
    ('twice', '@.n * 10 + @.k', 'num', '26'),
    ('string', '@.s', 'text', 's2'),
    ('inner', '@.q.n', 'num', '42'),
    ('in_list', '@.xs[0]', 'num', '2'),
]
LATE = [
    ('string', '@.s == "zz"', 'false'),
    ('number', '@.k == 6', 'true'),
    ('length', '@.xs.len() == 2', 'true'),
    ('in_list', '@.xs[1] == 20', 'true'),
]
# (name, declarations, the statement, the value printed after it, its text)
WRITES = [
    ('index_both_sides', 'var xs: [Int] = [1, 2, 3]\n    var c: [Int] = [0, 0, 5, 0]',
     'c[xs[i]] = c[xs[i]] + 1', 'c[2]', '6'),
    ('field_both_sides', '', '@.n = @.n + 1', '@.n', '3'),
    ('field_compound', '', '@.n += 5', '@.n', '7'),
    ('field_other', '', '@.k = @.n + @.k', '@.k', '8'),
    ('list_of_element', '', '@.xs[0] = @.n + 7', '@.xs[0]', '9'),
    ('element', 'var xs: [Int] = [1, 2, 3]', 'xs[i] = xs[i] + 1', 'xs[1]', '3'),
    ('element_compound', 'var xs: [Int] = [1, 2, 3]', 'xs[i] *= 4', 'xs[1]', '8'),
    ('element_grown', 'var xs: [Int] = []\n    for z in range(3) { xs.push(z + 1) }',
     'xs[i] = xs[i] + 1', 'xs[1]', '3'),
    ('element_fixed', 'var xs: [Int; 3] = [1, 2, 3]', 'xs[i] = xs[i] + 1', 'xs[1]', '3'),
    ('element_index', 'var xs: [Int] = [1, 2, 3]\n    var c: [Int] = [4, 5, 6]',
     'c[i] = xs[c[i] - 4]', 'c[1]', '2'),
    ('through_view', 'var own: [Int] = [1, 2, 3]\n    var c: [Int] = [0, 0, 5, 0]\n    val xs = own.view()',
     'c[xs[i]] = c[xs[i]] + 1', 'c[2]', '6'),
    ('through_mut_view', 'var own: [Int] = [1, 2, 3]\n    val xs = own.view_mut()',
     'xs[i] = xs[i] + 1', 'xs[1]', '3'),
]
PLACES = ['plain', 'closure', 'loop', 'task']


def cells(holder):
    for e in EARLY:
        for l in LATE:
            for p in PLACES:
                yield ('%s_then_%s_%s' % (e[0], l[0], p), '', 'val a = ' + e[1],
                       'val b = %s\n    %s(b, a)' % (l[1], e[2]), '%s %s' % (l[2], e[3]), p)
    for w in WRITES:
        for p in PLACES:
            yield ('%s_%s' % (w[0], p), w[1], w[2], 'println("{%s}")' % w[3], w[4], p)


def program(holder):
    decl, name = HOLDERS[holder]
    text, main, table = HEAD, '', []
    for n, (cell, more, first, rest, want, place) in enumerate(cells(holder)):
        args = 'i: Int'
        if decl is None:
            args = ('var l: [S], ' if holder == 'var_param' else 'l: [S], ') + args
            if holder == 'param' and '@' in first and re.search(r'^@\S* (.)?= ', first):
                continue            # (a parameter is not written)
        text += 'func c%d(%s) {\n' % (n, args)
        for d in (decl, more):
            if d:
                text += '    %s\n' % d
        if place == 'closure':
            text += '    call(func() {\n'
        elif place == 'loop':
            text += '    for turn in range(1) {\n'
        elif place == 'task':
            text += '    val t = spawn("t") {\n'
        text += '    %s\n' % first.replace('@', name + '[i]')
        line = text.count('\n')
        text += '    %s\n' % rest.replace('@', name + '[i]')
        text += {'plain': '', 'closure': '    })\n', 'loop': '    }\n',
                 'task': '    return 0\n    }\n    await t\n'}[place] + '}\n'
        table.append((n, cell, line, want))
        made, given = ('', '') if decl is not None else ('var own = three()  ', 'own, ')
        main += '    if cell == %d or cell < 0 { %sc%d(%si) }\n' % (n, made, n, given)
    text += '''func main(args: [String]) {
    val cell = args[0].to_int().expect("CELL")
    val i = args[1].to_int().expect("INDEX")
''' + main + '}\n'
    return text, table


def beside(c_text):
    """The lines that check an index and use it unchecked as well. (A store
    with a check of its own has it in the line before.)"""
    found, last = [], ''
    for line in c_text.split('\n'):
        before, last = last, line
        if '_oob(IRON_SITE' in before:
            continue
        # The place of a store into an array of fixed size is spelled out
        # with a check of its own, which covers nothing.
        if line.lstrip().startswith('(*&((*&'):
            line = line.split(' = ', 1)[-1]
        for m in re.finditer(r'iron_bounds_idx(?:_unless)?\(', line):
            depth, at = 0, m.end()
            while at < len(line) and (depth or line[at] != ','):
                depth += {'(': 1, '[': 1, ')': -1, ']': -1}.get(line[at], 0)
                at += 1
            index = line[m.end():at]
            if '[' + index + ']' in line or ', ' + index + ')' in line:
                found.append(line.strip())
                break
    return found


def run(cmd, d):
    p = subprocess.run(cmd, cwd=d, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
    return p.returncode, p.stdout.decode(errors='replace')


def one(ironc, work, holder):
    d = os.path.join(work, holder)
    os.makedirs(d, exist_ok=True)
    text, table = program(holder)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(text)
    rc, out = run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], d)
    if rc != 0:
        return len(table), ['%s: does not build: %s' % (holder, out[-1500:])]
    bad = []
    rc, out = run([ironc, 'build', '--borrow-check=off', '--emit-c', 'p.iron'], d)
    c_text = ''
    for base, _, names in os.walk(d):
        for n in names:
            if n.endswith('.c'):
                with open(os.path.join(base, n), errors='replace') as f:
                    c_text += f.read()
    if 'iron_bounds_idx(' not in c_text:
        bad.append('%s: no generated C to read' % holder)
    bad += ['%s: checks an index beside a use of it: %s' % (holder, l[:300]) for l in beside(c_text)]
    rc, out = run(['./p', '-1', '1'], d)
    lines = out.split('\n')
    if rc != 0 or len(lines) != len(table) + 1:
        bad.append('%s: %d lines (%d): %r' % (holder, len(lines) - 1, rc, out[-300:]))
    for (n, cell, line, want), got in zip(table, lines):
        if got != want:
            bad.append('%s %s: prints %r, not %r' % (holder, cell, got, want))
    for n, cell, line, want in table:
        rc, out = run(['./p', str(n), '700000000'], d)
        if 'out of bounds' not in out or 'p.iron:%d\n' % line not in out:
            bad.append('%s %s: does not stop at line %d: %d %r' % (holder, cell, line, rc, out[-200:]))
    return len(table), bad


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        print(__doc__)
        return 2
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    ironc, work = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    jobs = int(argv[argv.index('-j') + 1]) if '-j' in argv else 4
    total, bad = 0, []
    with ThreadPoolExecutor(jobs) as ex:
        for count, why in ex.map(lambda h: one(ironc, work, h), HOLDERS):
            total += count
            bad += why
    for why in bad:
        print('FAIL ' + why)
    if bad:
        print('bounds_order_matrix FAILED: %d faults in %d cells' % (len(bad), total))
        return 1
    print('bounds_order_matrix OK: %d cells' % total)
    return 0


if __name__ == '__main__':
    sys.exit(main())
