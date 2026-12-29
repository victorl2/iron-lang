#!/usr/bin/env python3
"""A type match on an interface value in an element of a view is lent it (#3172).

A type match whose subject cannot be copied is lent the value where it
lies (#2397). A subject read through a view (`match v[0]`, `match
v[i].shape`) was read as a copy the match dropped: the `drop` block of a
`nocopy` object ran for the copy and again for the array, and an arm that
replaced the element read what it had released. One program for every
combination that makes sense of

  reach   how the subject is reached (REACHES): an element of a view of an
          array of fixed size or of a bounded vector of interface values,
          a field, an optional field, an element of an array or of a list
          in an element of a view of a list of objects; by a view with a
          name, without one, a slice, a writable view, a view parameter;
          at an index that is written, a binding or a call; `list` and
          `fixed` are the same places without a view, for comparison
  kind    the implementor: with a `nocopy` object in its bytes, the same
          kept in a cell, one that can be copied and owns a list and a
          String, one that owns nothing
  act     what the arm does before it reads the value: nothing, replaces
          another element, returns from inside the arm, replaces the
          element, replaces the object around it, changes a list of the
          value where it lies, grows, clears or replaces the list, grows it
          and then replaces the element or clears it
  form    the match as a statement and as a value

Required of a build without the checker and of `--release` under valgrind when the
unchecked mode accepts the program: no memory error, no lost block, no
`drop` block that runs twice, and an index that is a call runs once. An
arm that changes nothing of the value ends normally, prints the value and
drops every object made once. An arm that changes it ends the same way or
is stopped by a message of the runtime. That mode may reject a
change under the arm with E0377.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]... [--stride N]
            [--expect-unkept] [--verdicts] [--default-only]

--expect-unkept is for a compiler from before the change: failures are
counted and at least one is required.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''var made: Int = 0
var asked: Int = 0
nocopy object Token {
    var n: Int
    var id: Int
    var xs: [String]
    init(n: Int) {
        made = made + 1
        self.n = n
        self.id = made
        self.xs = ["a string of token {n} that is long enough for the heap"]
    }
    readonly func read() -> Int { return self.n + self.xs.len() }
    drop { println("drop {self.id}") }
}
interface Shape {
    readonly func area() -> Int
    func change()
}
object Small impl Shape {
    var tok: Token
    init(i: Int) { self.tok = Token(i) }
    readonly func area() -> Int { return self.tok.read() }
    func change() { self.tok.xs = ["another string that is long enough for the heap"] }
}
object Wide impl Shape {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var tok: Token
    init(i: Int) {
        self.a = i
        self.b = i
        self.c = i
        self.d = i
        self.e = i
        self.f = i
        self.tok = Token(i)
    }
    readonly func area() -> Int { return self.a + self.tok.read() }
    func change() { self.tok.xs = ["another string that is long enough for the heap"] }
}
object Big impl Shape {
    var xs: [Int]
    var name: String
    init(i: Int) {
        self.xs = [i, i + 1, i + 2]
        self.name = "big {i} with a name that is long enough for the heap"
    }
    readonly func area() -> Int { return self.xs[0] + self.xs.len() }
    func change() { self.xs = [self.xs[0], 8, 9] }
}
object Dot impl Shape {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func area() -> Int { return self.n }
    func change() {}
}
func make(k: Int, i: Int) -> Shape {
    if k == 0 { return Small(i) }
    if k == 1 { return Wide(i) }
    if k == 2 { return Big(i) }
    return Dot(i)
}
object El {
    var pad: Int
    var shape: Shape
    var maybe: Shape?
    var two: [Shape; 2]
    var row: [Shape]
    var ins: [In]
    init(k: Int, i: Int) {
        self.pad = i
        self.shape = make(k, i)
        self.maybe = make(k, i)
        self.two = [make(3, 90), make(k, i)]
        self.row = [make(3, 90), make(k, i)]
        self.ins = [In(3, 90), In(k, i)]
    }
}
object In {
    var sh: Shape
    init(k: Int, i: Int) { self.sh = make(k, i) }
}
object D {
    var fx: [Shape; 2]
    var bd: [Shape; <=4]
    var el: [El]
    init(k: Int) {
        self.fx = [make(3, 90), make(k, 5)]
        self.bd = [make(3, 90), make(k, 5)]
        self.el = [El(3, 90), El(k, 5)]
    }
}
func at(i: Int) -> Int {
    asked = asked + 1
    return i
}
func show(n: Int) { println("read {n}") }
'''

KINDS = {
    # name: (k of make(), pattern, what the arm prints for 5)
    'small': (0, 'Small', 6),
    'wide': (1, 'Wide', 11),
    'big': (2, 'Big', 8),
    'dot': (3, 'Dot', 5),
}

# reach: (the view's source, the subject after the element `@`)
PLACES = {
    'fx': ('fx', '@', 'fx[1]'),
    'bd': ('bd', '@', 'bd[1]'),
    'field': ('el', '@.shape', 'el[1].shape'),
    'maybe': ('el', '@.maybe', 'el[1].maybe'),
    'two': ('el', '@.two[1]', 'el[1].two[1]'),
    'twoat': ('el', '@.two[at(1)]', 'el[1].two[1]'),
    'row': ('el', '@.row[1]', 'el[1].row[1]'),
    'rowget': ('el', '@.row.get(1)', 'el[1].row[1]'),
    'rowgetat': ('el', '@.row.get(at(1))', 'el[1].row[1]'),
    'ins': ('el', '@.ins[1].sh', 'el[1].ins[1].sh'),
    'insat': ('el', '@.ins[at(1)].sh', 'el[1].ins[1].sh'),
    'insget': ('el', '@.ins.get(1).sh', 'el[1].ins[1].sh'),
    'insgetat': ('el', '@.ins.get(at(1)).sh', 'el[1].ins[1].sh'),
}
# view: (line before, None when the function is given the view; element)
VIEWS = {
    'val': ('    val v = d.S.view()\n', 'v[1]'),
    'noname': ('', 'd.S.view()[1]'),
    'slice': ('    val v = d.S.view().slice(1, 2)\n', 'v[0]'),
    'mut': ('    var v = d.S.view_mut()\n', 'v[1]'),
    'bind': ('    val v = d.S.view()\n    val i = 1\n', 'v[i]'),
    'at': ('    val v = d.S.view()\n', 'v[at(1)]'),
    'sum': ('    val v = d.S.view()\n    val i = 0\n', 'v[i + 1]'),
    'param': (None, 'v[1]'),
    'paramat': (None, 'v[at(1)]'),
    'direct': ('', 'd.S[1]'),
}
ACTS = ['none', 'other', 'leave', 'replace', 'around', 'inplace', 'grow', 'clear', 'whole',
        'growreplace', 'growclear']
QUIET = ('none', 'other', 'leave')
FORMS = ['stmt', 'value']

STOPS = ('iron: ', 'Iron: ', 'index out of bounds')


def program(cell):
    place, view, kind, act, form = cell
    src, subj, direct = PLACES[place]
    before, elem = VIEWS[view]
    k, pat, _ = KINDS[kind]
    in_param = view in ('param', 'paramat')
    change = {
        'none': '',
        'other': 'd.%s = Dot(7)' % direct.replace('[1]', '[0]', 1),
        'leave': '',
        'replace': 'd.%s = Dot(7)' % direct,
        'around': None,
        'inplace': None,
        'grow': None, 'clear': None, 'whole': None, 'growreplace': None, 'growclear': None,
    }[act]
    if act == 'around':
        if src != 'el':
            change = 'd.%s = [Dot(7), Dot(8)]' % src
        else:
            change = 'd.el[1] = El(3, 7)'
    if act == 'inplace':
        if place == 'maybe':
            return None
        change = 'd.%s.change()' % direct
    if act in ('growreplace', 'growclear'):
        # The list leaves the buffer the view is of, then the element goes.
        if src != 'el':
            return None
        change = ('for i in range(20) { d.el.push(El(3, 7)) }\n    ' +
                  ('d.%s = Dot(7)' % direct if act == 'growreplace' else 'd.el.clear()'))
    if act in ('grow', 'clear', 'whole'):
        if src == 'fx':
            return None
        if act == 'grow':
            change = ('d.bd.push(Dot(7))' if src == 'bd' else
                      'for i in range(20) { d.el.push(El(3, 7)) }')
        elif act == 'clear':
            change = 'd.%s.clear()' % src
        else:
            if src == 'bd':
                return None
            change = 'd.el = [El(3, 7), El(3, 8)]'
    subject = subj.replace('@', elem.replace('S', src))
    vtype = '[Shape]' if src != 'el' else '[El]'
    o = HEAD
    pre = (before or '').replace('S', src)
    test, close = '', ''
    if place == 'maybe':
        test, close = '    if %s != null {\n' % subject, '    }\n'
        if 'at(' in subject or '+' in subject or view == 'noname':
            return None         # not narrowed by the test
    run = '' if act in ('none', 'leave') else '                g()\n'
    body = pre + test
    if form == 'stmt':
        body += '    match %s {\n        %s(q) -> {\n' % (subject, pat)
        body += run + '            show(q.area())\n'
        if act == 'leave':
            body += '            return 1\n'
        body += '        }\n        else -> println("no")\n    }\n'
    else:
        if act == 'leave':
            return None
        body += '    val r = match %s {\n        %s(q) -> {\n' % (subject, pat)
        body += run + '            q.area()\n        }\n        else -> 0\n    }\n    show(r)\n'
    body += close + '    return 2\n'
    if in_param:
        o += 'func body(v: View[%s], g: func() -> Void) -> Int {\n%s}\n' % (vtype[1:-1], body)
        call = 'body(d.%s.view(), g)' % src
        o += 'func work(d: shared D, g: func() -> Void) -> Int {\n    return %s\n}\n' % call
    else:
        o += 'func work(d: shared D, g: func() -> Void) -> Int {\n%s}\n' % body
    o += '''func alter_shared(d: shared D) {
    %s
}
func main() {
    val d = shared D(%d)
    val e = d
    val r = work(d, func() -> Void { alter_shared(e) })
    println("after")
    d.%s = Dot(17)
    println("end {made} {asked}")
}
''' % (change, k, direct)
    if act in ('clear', 'growclear'):
        o = o.replace('    d.%s = Dot(17)\n' % direct, '')     # it is gone
    if before:
        # A view with a name cannot be of what a handle reaches (E0370):
        # the array is in a global, and the change is made by a function
        # value that names it.
        for old, new in (('func at(', 'var d: D = D(3)\nfunc at('),
                         ('func work(d: shared D, ', 'func work('),
                         ('func alter_shared(d: shared D)', 'func alter_shared()'),
                         ('    val d = shared D(%d)\n    val e = d\n' % k, '    d = D(%d)\n' % k),
                         ('work(d, func() -> Void { alter_shared(e) })', 'work(alter_shared)')):
            assert old in o, old
            o = o.replace(old, new, 1)
    return o


def matrix():
    cells = []
    for place in PLACES:
        for view in VIEWS:
            for kind in KINDS:
                for act in ACTS:
                    for form in FORMS:
                        # Every place by every view by every act for the
                        # `nocopy` object in the bytes; the other kinds and
                        # the value form where the lowering differs.
                        if kind != 'small' and view not in ('val', 'noname', 'paramat', 'direct'):
                            continue
                        if form == 'value' and (kind == 'dot' or view not in ('at', 'noname')):
                            continue
                        if kind == 'dot' and act not in QUIET:
                            continue
                        c = (place, view, kind, act, form)
                        if program(c) is not None:
                            cells.append(c)
    return cells


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def verdict(cell, valgrind, d):
    place, view, kind, act, form = cell
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', '--leak-check=full',
                    '--show-leak-kinds=definite', './p'], d)
    if re.search(r'Invalid (read|write|free)|uninitialised|Mismatched', e):
        return False, 'invalid'
    drops = re.findall(r'^drop (\d+)$', o, re.M)
    if len(drops) != len(set(drops)):
        return False, 'dropped twice'
    last = re.search(r'^end (\d+) (\d+)$', o, re.M)
    if not last:
        if rc != -99 and act not in QUIET and any(s in e for s in STOPS):
            return True, 'stopped: ' + e.strip().split('\n')[0][:90]
        return False, 'rc=%d: %s' % (rc, (e.strip() or o.strip())[:300])
    if 'definitely lost' in e:
        return False, 'lost'
    if len(drops) != int(last.group(1)):
        return False, '%s made, %d dropped' % (last.group(1), len(drops))
    want = sum(x in ('twoat', 'rowgetat', 'insat', 'insgetat', 'at', 'paramat') for x in (place, view))
    if int(last.group(2)) != want:
        return False, 'index ran %s times, not %d' % (last.group(2), want)
    got = re.search(r'^read (\d+)$', o, re.M)
    if not got or int(got.group(1)) != KINDS[kind][2]:
        return False, 'read ' + (got.group(1) if got else 'nothing')
    return True, 'ran'


def one(args):
    ironc, work, cell, valgrind, modes = args
    name = '-'.join(cell)
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(cell))
    ok, end = True, ''
    for mode in modes:
        rc, o, e = run([ironc, 'build', '--borrow-check=off'] + mode + ['p.iron', '-o', 'p'], d)
        if rc != 0:
            codes = ','.join(sorted(set(re.findall(r'error\[(E\d+)\]', o + e))))
            end = 'rejected ' + codes if codes else 'no-build: ' + (o + e).strip()[-300:]
            ok = codes == 'E0377' and cell[3] not in ('none', 'leave')
            break
        ok, end = verdict(cell, valgrind, d)
        if not ok:
            end += ' ' + ' '.join(mode)
            break
    if ok:
        shutil.rmtree(d, ignore_errors=True)
    return name, ok, end


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('ironc', nargs='?')
    ap.add_argument('work', nargs='?')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only', action='append', default=[])
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--expect-unkept', action='store_true')
    ap.add_argument('--verdicts', action='store_true')
    ap.add_argument('--default-only', action='store_true')
    a = ap.parse_args()
    cells = [c for c in matrix() if all(o in '-'.join(c) for o in a.only)][::a.stride]
    if a.list:
        print('\n'.join('-'.join(c) for c in cells))
        return 0
    if not a.ironc or not a.work:
        ap.print_help()
        return 2
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('type_match_view_element_matrix SKIPPED (no valgrind)')
        return 0
    ironc, work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    modes = [[]] if a.default_only else [[], ['--release']]
    bad, counts = 0, {}
    with ThreadPoolExecutor(max_workers=a.j) as ex:
        for name, ok, end in ex.map(one, [(ironc, work, c, valgrind, modes) for c in cells]):
            key = end.split(':')[0]
            counts[key] = counts.get(key, 0) + 1
            if a.verdicts:
                print('%-40s %s' % (name, end), flush=True)
            if not ok:
                bad += 1
                print('%s %s: %s' % ('unkept' if a.expect_unkept else 'FAIL', name, end), flush=True)
    print('%d programs, %d failed (%s)' % (
        len(cells), bad, ', '.join('%s %d' % kv for kv in sorted(counts.items()))))
    if a.expect_unkept:
        return 0 if bad else 1
    if bad:
        return 1
    print('type_match_view_element_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
