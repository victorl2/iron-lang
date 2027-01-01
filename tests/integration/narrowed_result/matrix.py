#!/usr/bin/env python3
"""The result of a call that was lent a pointer into a narrowed `var` (#2768).

A pointer into the value of a local `var` that a null check or an `is` test
narrowed is lent to one call, as the address of a list element is: the
generated code gives it the generation of the call when the variable can be
given another value. What the callee hands back or keeps is stale once the
call has returned:

    if o != null { quiet(first(o)) }    # func first(p: *Holder) -> *Holder
    o = null

Before #2768 the checker accepted these, and the build without it stopped.

One program for every combination that makes sense of

  place    what is lent: the value of a `Holder?`, an object in the value,
           an element of an array in it, an object in an implementor
  carrier  how it comes back: the pointer, an object with it, a list, a
           closure, the address a method returns
  use      what is done with it: where the call is written (given to a
           function, a field read, a whole value given on, returned), bound
           first, stored by a setter, a method, `push` or `put`
  change   what makes the variable one that can change: null or another
           value after the use, an assignment before the check, the variable
           given to a `var` parameter, `take()`, nothing at all

`off` accepts every program. Where the variable can change, `on` and
`strict` report E0376 and the run stops with `stale pointer dereference`.
Where it cannot, all accept it and the run prints what it must. The near
misses are correct programs next to these.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--stride N] [--verdicts]
"""
import argparse
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STALE = 'stale pointer dereference'
N1 = 'NAME NUMBER 11 LONG ENOUGH FOR THE HEAP\n'
N7 = 'NAME NUMBER 17 LONG ENOUGH FOR THE HEAP\n'

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    var n: Int
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
    }
    func me() -> *Holder { return self }
}
object Inner {
    val h: Holder
    init(i: Int) { self.h = Holder(i) }
}
object Row {
    val a: [Holder; 2]
    init(i: Int) { self.a = [Holder(0), Holder(i)] }
}
interface Shape {
    func area() -> Int
}
object Case impl Shape {
    val h: Holder
    init(i: Int) { self.h = Holder(i) }
    func area() -> Int { return 1 }
}
object Dot impl Shape {
    func area() -> Int { return 2 }
}
object Keep { val p: *Holder }
object Link { val p: *Holder }
object Hub {
    var p: ?*Holder
    init() { self.p = null }
    func set(p: *Holder) { self.p = p }
}
var base: Holder = Holder(7)
func first(p: *Holder) -> *Holder { return p }
func mk(p: *Holder) -> Keep { return Keep(p) }
func mkl(p: *Holder) -> [*Holder] { return [p] }
func mkf(p: *Holder) -> func() -> Void { return func() { println(p.note.upper()) } }
func quiet(p: *Holder) { println(p.note.upper()) }
func quietk(k: Keep) { println(k.p.note.upper()) }
func quietl(l: [*Holder]) { println(l[0].note.upper()) }
func runf(f: func() -> Void) { f() }
func keep(var h: Hub, p: *Holder) { h.p = p }
func keepl(var l: [*Holder], p: *Holder) { l.push(p) }
func nul(var o: Holder?) { o = null }
func nuli(var o: Inner?) { o = null }
func nulr(var o: Row?) { o = null }
func dots(var s: Shape) { s = Dot() }
'''

# place: (the type, a value, the test, what is lent, the other value, the
# function with a `var` parameter)
PLACES = {
    'value': ('Holder?', 'Holder(%d)', 'o != null', 'o', 'null', 'nul'),
    'part': ('Inner?', 'Inner(%d)', 'o != null', 'o.h', 'null', 'nuli'),
    'array': ('Row?', 'Row(%d)', 'o != null', 'o.a[1]', 'null', 'nulr'),
    'iface': ('Shape', 'Case(%d)', 'o is Case', 'o.h', 'Dot()', 'dots'),
}
# carrier: (the call, the pointer in its result, what takes the whole result)
CARRIERS = {
    'pointer': ('first(%s)', '%s', 'quiet'),
    'object': ('mk(%s)', '%s.p', 'quietk'),
    'list': ('mkl(%s)', '%s[0]', 'quietl'),
    'closure': ('mkf(%s)', None, 'runf'),
    'method': ('%s.me()', '%s', 'quiet'),
}
USES = ('reader', 'field', 'whole', 'bound', 'returned')
STORES = {
    'setter': ('var h = Hub()', 'keep(h, %s)', 'val q = h.p\n        if q != null { quiet(q) }'),
    'self': ('var h = Hub()', 'h.set(%s)', 'val q = h.p\n        if q != null { quiet(q) }'),
    'push': ('var l: [*Holder] = []', 'l.push(%s)', 'quiet(l[0])'),
    'pushed_by': ('var l: [*Holder] = []', 'keepl(l, %s)', 'quiet(l[0])'),
    'put': ('var m: Map[Int, *Holder] = Map[Int, *Holder]()', 'm.put(1, %s)',
            'val q = m.get(1)\n        if q != null { quiet(q) }'),
}
CHANGES = ('after', 'other', 'before', 'given', 'taken', 'never')


def around(place, change, setup, body, ret=''):
    """`body` where the variable is narrowed, in a function `f`."""
    typ, value, test, _, other, by = PLACES[place]
    one = value % 1
    lines = ['var o: %s = %s' % (typ, value % 5 if change == 'before' else one)]
    if change == 'before':
        lines.append('o = ' + one)
    if setup:
        lines.append(setup)
    lines += ['if %s {' % test, '    ' + body, '}']
    if change == 'after':
        lines.append('o = ' + other)
    elif change == 'other':
        lines.append('o = ' + value % 9)
    elif change == 'given':
        lines.append(by + '(o)')
    elif change == 'taken':
        lines.append('val gone = o.take()')
    if ret:
        lines.append('return base')
    return 'func f()%s {\n    %s\n}\n' % (ret, '\n    '.join(lines))


def matrix():
    out = []
    # `take()` is for a value that holds a list.
    listed = HEAD.replace('    var n: Int\n', '    var n: Int\n    var l: [Int]\n', 1).replace(
        '        self.n = i\n', '        self.n = i\n        self.l = [i]\n', 1)
    for place, spec in PLACES.items():
        for change in CHANGES:
            stops = change != 'never'
            head = listed if change == 'taken' else HEAD
            for carrier, (call, part, whole) in CARRIERS.items():
                if change == 'taken' and (place, carrier) != ('value', 'method'):
                    continue        # E0338: an address of it is taken
                result = call % spec[3]
                for use in USES:
                    if part is None and use in ('reader', 'field', 'returned'):
                        continue
                    if carrier == 'pointer' and use == 'whole':
                        continue
                    if use == 'returned':
                        if not stops:
                            continue    # the variable ends with the function
                        src = around(place, change, '', 'return ' + part % result, ' -> *Holder')
                        main = 'quiet(f())'
                    else:
                        body = {
                            'reader': lambda: 'quiet(%s)' % (part % result),
                            'field': lambda: 'println(%s.note.upper())' % (part % result),
                            'whole': lambda: '%s(%s)' % (whole, result),
                            'bound': lambda: 'val q = %s\n        %s(q)' % (result, whole),
                        }[use]()
                        src, main = around(place, change, '', body), 'f()'
                    out.append(('-'.join((place, change, carrier, use)),
                                head + src + 'func main() { %s }\n' % main, None if stops else N1))
            for store, (setup, call, use) in STORES.items():
                if change == 'taken':
                    continue
                if place == 'value' and store in ('push', 'put'):
                    continue        # E0270: the value itself is not put in a list
                src = around(place, change, setup, call % spec[3] + '\n        ' + use)
                out.append(('-'.join((place, change, 'stored', store)),
                            head + src + 'func main() { f() }\n', None if stops else N1))
    return out


def near_misses():
    """Correct programs next to those of the matrix."""
    decls = '''func other(p: *Holder) -> *Holder { return base }
func second(p: *Holder, q: *Holder) -> *Holder { return q }
func number(p: *Holder) -> Int { return p.n }
func text(p: *Holder) -> String { return p.note }
func inside(x: *Link) -> *Holder { return x.p }
func give(var o: Holder?) {
    if o != null { quiet(first(o)) }
    o = null
}
func count(p: *Int) { println("{p}") }
val GO: Holder? = Holder(1)
val GS: Shape = Case(1)
'''
    o = 'var o: Holder? = Holder(1)\n    if o != null {\n        %s\n    }\n    o = null'
    link = 'val b = Holder(1)\n    var o: Link? = Link(b)\n    if o != null {\n        %s\n    }\n    o = null'
    cases = {
        'itself': (o % 'quiet(o)', N1),
        'other': (o % 'quiet(other(o))', N7),
        'second': (o % 'val b = Holder(7)\n        quiet(second(o, b))', N7),
        'number': (o % 'println("{number(o)}")', '1\n'),
        'text': (o % 'val t = text(o)\n        println(t.upper())', N1),
        'unused': (o % 'val q = first(o)\n        println("done")', 'done\n'),
        'statement': (o % 'first(o)\n        println("done")', 'done\n'),
        'rebound': (o % 'var q = first(o)\n        q = base\n        quiet(q)', N7),
        'val_first': (o % 'val h = o\n        val q = first(h)\n        quiet(q)', N1),
        # The pointer the value holds is not the value.
        'pointer_in_value': (link % 'val q = inside(o)\n        quiet(q)\n        quiet(inside(o))', N1 + N1),
        'pointer_field': (link % 'quiet(first(o.p))', N1),
        # Not lent to a call: good until the variable is left null.
        'bound_part': ('var o: Holder? = Holder(1)\n    if o != null {\n        val p: *Int = o.n\n'
                       '        count(p)\n    }\n    o = null', '1\n'),
        'built': ('var o: Inner? = Inner(1)\n    if o != null { quiet(Keep(o.h).p) }\n    o = null', N1),
        # A setter's pointer may be copied and tested; reading it is the error.
        'setter_tested': (o % 'var h = Hub()\n        keep(h, o)\n        if h.p != null { println("set") }',
                          'set\n'),
        # A `var` parameter is a place of the caller.
        'parameter': ('var o: Holder? = Holder(1)\n    give(o)', N1),
        # A module `val` is never assigned: the build stopped these (#2768).
        'global_optional': ('if GO != null {\n        val q = first(GO)\n        quiet(q)\n    }', N1),
        'global_interface': ('if GS is Case { quiet(first(GS.h)) }', N1),
    }
    return [('near-' + k, HEAD + decls + 'func main() {\n    %s\n}\n' % body, want)
            for k, (body, want) in cases.items()]


def run(cmd, cwd):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=120, errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def one(ironc, work, name, src, want):
    with open(os.path.join(work, name + '.iron'), 'w') as f:
        f.write(src)
    bad, seen = [], []
    for mode in ('off', 'on', 'strict'):
        rc, o, e = run([ironc, 'check', '--borrow-check=' + mode, name + '.iron'], work)
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        expect = ['E0376'] if want is None and mode != 'off' else []
        seen.append(','.join(codes) or 'ok')
        if codes != expect or (rc != 0) != bool(expect):
            bad.append('%s: %s' % (mode, seen[-1] if rc != -99 else 'timeout'))
    rc, o, e = run([ironc, 'build', '--borrow-check=off', name + '.iron', '-o', name], work)
    exe = os.path.join(work, name)
    if rc != 0:
        bad.append('build: ' + (o + e).strip()[-300:])
    else:
        rc, o, e = run([exe], work)
        os.remove(exe)
        if want is None:
            seen.append('stopped' if STALE in e and rc != 0 else 'went on')
            if seen[-1] != 'stopped':
                bad.append('run: rc=%d out=%r err=%r' % (rc, o[-200:], e[-200:]))
        else:
            seen.append('clean' if rc == 0 and o == want else 'rc=%d' % rc)
            if seen[-1] != 'clean':
                bad.append('run: rc=%d out=%r err=%r' % (rc, o[-200:], e[-200:]))
    return name, bad, seen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--verdicts', action='store_true')
    a = ap.parse_args()
    cells = matrix()
    progs = [p for p in cells[::a.stride] + near_misses() if a.only in p[0]]
    if not progs:
        print('no program is named like %r' % a.only)
        return 2
    ironc, work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    os.makedirs(work, exist_ok=True)
    failed = 0
    with ThreadPoolExecutor(a.j) as ex:
        for name, bad, seen in ex.map(lambda p: one(ironc, work, *p), progs):
            if a.verdicts:
                print('%s: %s' % (name, ' '.join(seen)))
            if bad:
                failed += 1
                print('FAIL %s: %s' % (name, '; '.join(bad)))
    print('narrowed_result_matrix %s (%d of %d programs, %d in the matrix)' %
          ('FAILED' if failed else 'OK', len(progs) - failed, len(progs), len(cells)))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
