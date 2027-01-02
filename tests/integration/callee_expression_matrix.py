#!/usr/bin/env python3
"""A callee that is an expression is the last operand of its call (#2807).

`pick()(xs[0], 1)` evaluates the arguments, then `pick()`, then makes the
call. The checker read the callee first, so a change it makes to what an
argument refers to was no later change, and a change an argument makes to
what the callee reads was no earlier one.

The oracle is the same call written with the callee's work as an argument,
in the place where it is evaluated, which the checker always read in order:

  held   `pick()(ARG, 1)`      beside  `hs[0](ARG, change())`
         the argument is held while the callee expression runs
  read   `fs[rd(X)](change())` beside  `hs[0](change(), rd(X))`
         the callee expression reads after the arguments have run

(`hs[0]` is a function value nothing is known of, as the callee of the
first column is. The result of the result of a call runs one such value
more before the call, and its twin does too: `hs[0](ARG, step(change())(0))`.
`make(change()).f.copy()(ARG, 1)` is the exception: it reads a field, and
what it reaches the field through runs first, so its twin has the work as
the first argument.)

by what is held or read, how the callee is written (the result of a call,
of a method, of the result of a call, an element by `[]` and by `get`) and
what the change does (grows the list or ends the check, clears it, changes
another one, changes nothing). For each pair, in the modes off, on and
strict, the two are accepted or refused alike, and a pair that is accepted
without the checker is run under valgrind: no invalid read or write, and
both print the same or stop with the same message.

  callee_expression_matrix.py IRONC [--jobs N] [--part K/N] [--only TEXT]
                              [--verdicts]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

MODES = ('off', 'on', 'strict')
CALLEES = ('call', 'method', 'chain', 'element', 'get', 'copied')
# The callee that is evaluated first, and the twin of each.
TWINS = {'chain': 'twin_chain', 'copied': 'twin_first'}
CHANGES = ('first', 'second', 'other', 'none')

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    init(i: Int) { self.note = name(i) }
}
object Bx {
    var h: Holder?
    var n: Int?
    init(i: Int) {
        self.h = Holder(i)
        self.n = i
    }
}
var xs: [Holder] = [Holder(1), Holder(2)]
var zs: [Holder] = [Holder(5), Holder(6)]
func other() -> Int {
    for i in range(40) { zs.push(Holder(i)) }
    return 0
}
func none() -> Int { return 0 }
func same(n: Int) -> Int { return n }
func step(n: Int) -> func(Int) -> Int { return same }
'''

GROW = '    for i in range(40) { %s.push(%s) }\n'
CLEAR = '    %s.clear()\n'

# name: (declaration in main, the argument, its parameter type, how the
# callee prints it, the change's parameter, the change's argument, the two
# changes)
HELD = {
    'pointer_global': ('', 'xs[0]', '*Holder', 'p.note.upper()', '', '',
                       GROW % ('xs', 'Holder(i)'), CLEAR % 'xs'),
    'pointer_local': ('var l = [Holder(1), Holder(2)]', 'l[0]', '*Holder', 'p.note.upper()',
                      'var l: [Holder]', 'l', GROW % ('l', 'Holder(i)'), CLEAR % 'l'),
    'pointer_part': ('', 'xs[0].note', '*String', 'p.upper()', '', '',
                     GROW % ('xs', 'Holder(i)'), CLEAR % 'xs'),
    'pointer_number': ('var l = [7, 8]', 'l[0]', '*Int', '"{p}"', 'var l: [Int]', 'l',
                       GROW % ('l', 'i'), CLEAR % 'l'),
    'view_global': ('', 'xs.view()', 'View[Holder]', 'p[0].note.upper()', '', '',
                    GROW % ('xs', 'Holder(i)'), CLEAR % 'xs'),
    'view_local': ('var l = [7, 8]', 'l.view()', 'View[Int]', '"{p[0]}"', 'var l: [Int]', 'l',
                   GROW % ('l', 'i'), CLEAR % 'l'),
    'view_named': ('var l = [7, 8]\n    val v = l.view()', 'v', 'View[Int]', '"{p[0]}"',
                   'var l: [Int]', 'l', GROW % ('l', 'i'), CLEAR % 'l'),
    'value_element': ('var l = [name(1), name(2)]', 'l[0]', 'String', 'p.upper()',
                      'var l: [String]', 'l', GROW % ('l', 'name(i)'), CLEAR % 'l'),
    'value_list': ('var l = [name(1), name(2)]', 'l', '[String]', '"{p.len()}"',
                   'var l: [String]', 'l', GROW % ('l', 'name(i)'), CLEAR % 'l'),
    'number': ('var l = [7, 8]', 'l[0]', 'Int', '"{p}"', 'var l: [Int]', 'l',
               GROW % ('l', 'i'), CLEAR % 'l'),
}

# name: (declaration in main, what the callee reads, the type `rd` takes,
# how `rd` prints it, the test around the call, the change's parameter, its
# argument, the two changes, is the call in a function with a `var` parameter)
READ = {
    'null_number': ('var l: Int? = 5', 'l', 'Int', '"{p}"', 'l != null', 'var l: Int?', 'l',
                    '    l = null\n', '    l = 9\n', False),
    'null_object': ('var l: Holder? = Holder(1)', 'l', 'Holder', 'p.note', 'l != null',
                    'var l: Holder?', 'l', '    l = null\n', '    l = Holder(3)\n', False),
    'null_field': ('var b = Bx(4)', 'b.h', 'Holder', 'p.note', 'b.h != null', 'var b: Bx', 'b',
                   '    b.h = null\n', '    b = Bx(8)\n', False),
    'null_field_number': ('var b = Bx(4)', 'b.n', 'Int', '"{p}"', 'b.n != null', 'var b: Bx', 'b',
                          '    b.n = null\n', '    b = Bx(8)\n', False),
    'null_parameter': ('var l: Holder? = Holder(1)', 'l', 'Holder', 'p.note', 'l != null',
                       'var l: Holder?', 'l', '    l = null\n', '    l = Holder(3)\n', True),
    'view_named': ('var l = [7, 8]\n    val v = l.view()', 'v', 'View[Int]', '"{p[0]}"', '',
                   'var l: [Int]', 'l', GROW % ('l', 'i'), CLEAR % 'l', False),
    'view_taken': ('var l = [7, 8]', 'l.view()', 'View[Int]', '"{p.len()}"', '', 'var l: [Int]',
                   'l', GROW % ('l', 'i'), CLEAR % 'l', False),
    'element': ('var l = [name(1), name(2)]', 'l[0]', 'String', 'p', '', 'var l: [String]', 'l',
                GROW % ('l', 'name(i)'), CLEAR % 'l', False),
    'global_element': ('', 'xs[0]', '*Holder', 'p.note', '', '', '', GROW % ('xs', 'Holder(i)'),
                       CLEAR % 'xs', False),
}
for name, like, test in (('own_number', 'null_number', ''), ('own_field', 'null_field_number', ''),
                         ('own_parameter', 'null_parameter', ''), ('own_beside_outer', 'null_number', None),
                         ('own_field_beside_outer', 'null_field_number', None),
                         ('own_wrong_way', 'null_number', None), ('own_or', 'null_field_number', '')):
    row = list(READ[like])
    row[4] = row[4] if test is None else test
    READ[name] = tuple(row)
# What the callee reads behind a test of its own, which runs when it does.
OWN = {
    'own_number': '%(x)s != null and seen(%(x)s)',
    'own_field': '%(x)s != null and seen(%(x)s)',
    'own_parameter': '%(x)s != null and seen(%(x)s)',
    'own_beside_outer': '%(x)s != null and seen(%(x)s)',
    'own_field_beside_outer': '%(x)s != null and seen(%(x)s)',
    'own_wrong_way': '%(x)s == null and seen(%(x)s)',
    'own_or': '%(x)s == null or seen(%(x)s)',
}


def changer(change, param, arg, first, second):
    """The function that makes the change, and the call of it."""
    if change in ('other', 'none'):
        return '', '%s()' % change
    body = first if change == 'first' else second
    return 'func chg(%s) -> Int {\n%s    return 0\n}\n' % (param, body), 'chg(%s)' % arg


def callee_of(callee, work, ft):
    """Declarations, a line of main, and the callee that runs `work`."""
    if callee == 'element':
        return '', 'val fs = [take]', 'fs[%s]' % work
    if callee == 'get':
        return '', 'val fs = [take]', 'fs.get(%s)' % work
    if callee == 'method':
        return ('object Picker {\n    val k: Int\n    func pick(n: Int) -> %s { return take }\n}\n' % ft,
                'var pk = Picker(1)', 'pk.pick(%s)' % work)
    if callee == 'copied':
        return ('object Maker {\n    val f: %s\n}\n'
                'func make(n: Int) -> Maker { return Maker(take) }\n' % ft,
                '', 'make(%s).f.copy()' % work)
    if callee == 'chain':
        return ('func pick(n: Int) -> %s { return take }\n'
                'func pick2(n: Int) -> func(Int) -> %s { return pick }\n' % (ft, ft),
                '', 'pick2(%s)(0)' % work)
    return 'func pick(n: Int) -> %s { return take }\n' % ft, '', 'pick(%s)' % work


def beside(twin, work):
    return 'step(%s)(0)' % work if twin == 'twin_chain' else work


def held_program(what, callee, change):
    decl, arg, ty, show, param, given, first, second = HELD[what]
    chg, work = changer(change, param, given, first, second)
    src = HEAD + chg + 'func take(p: %s, n: Int) { println(%s) }\n' % (ty, show)
    ft = 'func(%s, Int) -> Void' % ty
    if callee == 'twin_first':
        src += 'func first(n: Int, p: %s) { println(%s) }\n' % (ty, show)
        line, call = 'val hs = [first]', 'hs[0](%s, %s)' % (work, arg)
    elif callee.startswith('twin'):
        line, call = 'val hs = [take]', 'hs[0](%s, %s)' % (arg, beside(callee, work))
    else:
        more, line, target = callee_of(callee, work, ft)
        src += more
        call = '%s(%s, 0)' % (target, arg)
    return src + 'func main() {\n' + ''.join('    %s\n' % s for s in (decl, line) if s) + \
        '    %s\n    println("end")\n}\n' % call


def read_program(what, callee, change):
    decl, place, ty, show, test, param, given, first, second, in_func = READ[what]
    chg, work = changer(change, param, given, first, second)
    src = HEAD + chg + 'func rd(p: %s) -> Int {\n    println(%s)\n    return 0\n}\n' % (ty, show)
    src += 'func out(n: Int) { println("out") }\n'
    read = 'rd(%s)' % place
    if what in OWN:
        src += 'func at(b: Bool) -> Int { return 0 }\nfunc seen(p: %s) -> Bool { return rd(p) == 0 }\n' % ty
        read = 'at(%s)' % (OWN[what] % {'x': place})
    if callee.startswith('twin'):
        src += 'func take(n: Int, k: Int) { println("out") }\n'
        pair = (read, work) if callee == 'twin_first' else (work, beside(callee, read))
        line, call = 'val hs = [take]', 'hs[0](%s, %s)' % pair
    else:
        src += 'func take(n: Int) { println("out") }\n'
        more, line, target = callee_of(callee, read, 'func(Int) -> Void')
        src += more
        call = '%s(%s)' % (target, work)
    body = '    %s\n' % line if line else ''
    body += '    if %s { %s }\n' % (test, call) if test else '    %s\n' % call
    if in_func:
        src += 'func run(%s) {\n%s}\n' % (param, body)
        body = '    run(%s)\n' % given
    return src + 'func main() {\n' + ('    %s\n' % decl if decl else '') + body + \
        '    println("end")\n}\n'


def cells():
    for family, table in (('held', HELD), ('read', READ)):
        for what in table:
            for change in CHANGES:
                yield family, what, change


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, valgrind, d, stem, src):
    """What each mode says of the program, and how it ends."""
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    said = []
    for mode in MODES:
        rc, o, e = run([ironc, 'check', '--borrow-check=' + mode, stem + '.iron'], d)
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        said.append('ok' if rc == 0 else ','.join(codes) or 'rc=%d' % rc)
    end = ''
    if said[0] == 'ok':
        rc, o, e = run([ironc, 'build', '--borrow-check=off', stem + '.iron', '-o', stem], d)
        if rc != 0:
            return said, 'no-build: ' + (o + e).strip()[-300:]
        cmd = [valgrind, '-q'] if valgrind else []
        rc, o, e = run(cmd + ['./' + stem], d)
        os.remove(os.path.join(d, stem))
        stop = re.search(r'^iron: .*$', e, re.M)
        end = o + (stop.group(0) if stop else '')
        if 'Invalid read' in e or 'Invalid write' in e:
            end = 'INVALID ' + end
        elif rc != 0 and not stop:
            end = 'rc=%d ' % rc + end + e[:200]
    return said, end


# What a program that has an error of another kind would say.
BORROW = {'E0217', 'E0370', 'E0377'}


def one(job):
    ironc, valgrind, work, (family, what, change) = job
    write = held_program if family == 'held' else read_program
    d = os.path.join(work, '-'.join((family, what, change)))
    os.makedirs(d)
    twins = {t: outcome(ironc, valgrind, d, t, write(what, t, change))
             for t in ('twin', 'twin_chain', 'twin_first')}
    rows = []
    for callee in CALLEES:
        twin, twin_end = twins[TWINS.get(callee, 'twin')]
        said, end = outcome(ironc, valgrind, d, callee, write(what, callee, change))
        bad = []
        for mode, a, b in zip(MODES, said, twin):
            if (a == 'ok') != (b == 'ok'):
                bad.append('%s: %s, and %s as an argument' % (mode, a, b))
            for codes in (a, b):
                if codes != 'ok' and not set(codes.split(',')) <= BORROW:
                    bad.append('%s: not a borrow error: %s' % (mode, codes))
        for e in (end, twin_end):
            if e.startswith(('INVALID', 'rc=', 'no-build')):
                bad.append(e)
        if said[0] == twin[0] == 'ok' and end != twin_end:
            bad.append('ends %r, and %r as an argument' % (end, twin_end))
        rows.append(('-'.join((family, what, change, callee)), said, end, bad))
    shutil.rmtree(d)
    return rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--part', default='0/1')
    ap.add_argument('--only', default='')
    ap.add_argument('--verdicts', action='store_true')
    a = ap.parse_args()
    k, n = (int(x) for x in a.part.split('/'))
    todo = [c for c in cells() if a.only in '-'.join(c)][k::n]
    valgrind = shutil.which('valgrind')
    with tempfile.TemporaryDirectory() as work:
        with ThreadPoolExecutor(max_workers=a.jobs) as ex:
            rows = [r for rs in ex.map(one, [(os.path.abspath(a.ironc), valgrind, work, c)
                                             for c in todo]) for r in rs]
    failed = refused = 0
    for name, said, end, bad in rows:
        if a.verdicts:
            print('%-40s %-28s %r' % (name, ' '.join(said), end))
        for b in bad:
            print('FAIL %s: %s' % (name, b))
        failed += bool(bad)
        refused += said[1] != 'ok'
    print('%d programs, %d refused with the checker, %d failed%s'
          % (len(rows), refused, failed, '' if valgrind else ' (no valgrind: run without it)'))
    if not rows or failed:
        return 1
    print('callee_expression_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
