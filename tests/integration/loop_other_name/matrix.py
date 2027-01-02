#!/usr/bin/env python3
"""The element of a `for` loop changed through an interface under another name,
or under the inner loop of a nest (#2856).

The variable of a `for` loop is the element as it sits in the list (manual
6.9.7). A change of the element made by a method called through an interface
was accepted where the function that loops cannot tell that it is its own
list: the list is behind `self` or a `var` parameter and the method reaches it
by a global. Such a program stops at the pin of what the element owns.

One program for every combination of

  shape   what the loop is over and who runs the change (SHAPES)
  kind    what of the element is changed (KINDS): a builder, a list or a
          String in it, a number, or the list the loop is over (`whole`)
  route   direct: the method of the interface is called in the loop;
          func: a function called there calls it; object: the same change by
          a function the code names, which is the reference
  target  same: the object the loop is over; other: another one
  order   after: the variable is read after the change; before: only before

It requires of each

  - off accepts it, `on` and `strict` agree, and no error but E0377;
  - a program that stops without the checker is E0377 with it, and one that
    is accepted runs to its end. The exception is `whole` through an
    interface, which the manual leaves to the run-time check of the loop
    (not in a nest, where the list is a part of the outer element);
  - a number changes nothing the loop holds, and another object is another
    list: accepted, but for `direct` in the shapes of COARSE, where the rule
    for the variable of a loop answers in the function that loops and does
    not ask which object the caller has;
  - what is refused through an interface is refused by name;
  - a loop around a function it was given (NO_PARAM) that is done with its
    variable before it runs the function is accepted through an interface.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--stride N]
"""
import argparse
import itertools
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

KINDS = {
    # field, its first value, the change, the read
    'builder': ('var v: StringBuilder', 'self.v = StringBuilder()\n        self.v.push_str(nm(i))',
                'v.push_str(nm(6) + nm(7) + nm(8) + nm(9))',
                'val b = r.v.bytes()\n            println("{b[0]} {r.n}")'),
    'list': ('var v: [String]', 'self.v = [nm(i), nm(i + 1)]', 'v = [nm(9)]', 'println("{r.v[0]} {r.n}")'),
    'string': ('var v: String', 'self.v = nm(i)', 'v = nm(9)', 'println("{r.v}")'),
    'number': ('var v: Int', 'self.v = i', 'v = 5', 'println("{r.v}")'),
    'whole': ('var v: String', 'self.v = nm(i)', None, 'println("{r.v}")'),
}

HEAD = '''func nm(i: Int) -> String { return "name number {i} long enough for the heap" }
object Row {
    var n: Int
    @FIELD@
    init(i: Int) {
        self.n = i
        @FIRST@
    }
}
object Deep {
    var items: [Row]
    init() { self.items = [Row(1), Row(2)] }
}
interface Act {
    readonly func act()
}
object Idle impl Act {
    var k: Int
    init() { self.k = 0 }
    readonly func act() {}
}
object Grow impl Act {
    var k: Int
    init() { self.k = 0 }
    readonly func act() { @CHANGE@ }
}
func pick(n: Int) -> Act {
    if n > 0 { return Grow() }
    return Idle()
}
var held: Act = Idle()
func through() { held.act() }
func named() { @CHANGE@ }
'''

OWN = '''object H {
    var rows: @ROWS@
    init() { self.rows = @INIT@ }
    @METHOD@
}
var g: H = H()
var o: H = H()
'''
ROWS, FIXED, NEST = ('[Row]', '[Row(1), Row(2)]'), ('[Row; 2]', '[Row(1), Row(2)]'), ('[Deep]', '[Deep(), Deep()]')


def own(rows, method):
    return OWN.replace('@ROWS@', rows[0]).replace('@INIT@', rows[1]).replace('@METHOD@', method)


LOOP = '''for r in @OVER@ {
            @BODY@
        }'''
METHOD = 'func go(a: Act) {\n        ' + LOOP.replace('@OVER@', 'self.rows') + '\n    }'
GIVEN = 'func go(f: func() -> Void) {\n        ' + LOOP.replace('@OVER@', 'self.rows') + '\n    }'

# The declarations, what the loop runs, the element, the call in main. @RUN@
# is the change by the route.
SHAPES = {
    'self': (own(ROWS, METHOD), '@RUN@', 'rows', 'g.go(a)'),
    'param': (own(ROWS, '') + 'func go(var h: H, a: Act) {\n        ' + LOOP.replace('@OVER@', 'h.rows') + '\n}\n',
              '@RUN@', 'rows', 'go(g, a)'),
    'list': ('var g: [Row] = [Row(1), Row(2)]\nvar o: [Row] = [Row(1), Row(2)]\n'
             'func go(var h: [Row], a: Act) {\n        ' + LOOP.replace('@OVER@', 'h') + '\n}\n',
             '@RUN@', '', 'go(g, a)'),
    'relay': (own(ROWS, METHOD + '\n    func run(a: Act) { self.go(a) }'), '@RUN@', 'rows', 'g.run(a)'),
    'fixed': (own(FIXED, METHOD), '@RUN@', 'rows', 'g.go(a)'),
    'nest': (own(NEST, 'func go(a: Act) {\n        for d in self.rows {\n        ' +
                 LOOP.replace('@OVER@', 'd.items') + '\n        }\n    }'), '@RUN@', 'rows[0].items', 'g.go(a)'),
    'gnest': ('var g: [Deep] = [Deep(), Deep()]\nvar o: [Deep] = [Deep(), Deep()]\nfunc go(a: Act) {\n'
              '        for d in g {\n        ' + LOOP.replace('@OVER@', 'd.items') + '\n        }\n}\n',
              '@RUN@', '[0].items', 'go(a)'),
    'lambda': (own(ROWS, METHOD) + 'func apply(f: func() -> Void) { f() }\n',
               'apply(func() { @RUN@ })', 'rows', 'g.go(a)'),
    'given': (own(ROWS, GIVEN) + 'func step() { @RUN@ }\n', 'f()', 'rows', 'g.go(step)'),
    'givenlambda': (own(ROWS, GIVEN), 'f()', 'rows', 'g.go(func() { @RUN@ })'),
    'givenglobal': (own(ROWS, '') + 'func go(f: func() -> Void) {\n        ' + LOOP.replace('@OVER@', 'g.rows') +
                    '\n}\nfunc step() { @RUN@ }\n', 'f()', 'rows', 'go(step)'),
}
VIEW = 'func go(a: Act) {\n        ' + LOOP.replace('@OVER@', 'self.rows.view()') + '\n    }'
SHAPES.update({
    'view': (own(ROWS, VIEW), '@RUN@', 'rows', 'g.go(a)'),
    'nestview': (own(NEST, 'func go(a: Act) {\n        for d in self.rows {\n        ' +
                     LOOP.replace('@OVER@', 'd.items.view()') + '\n        }\n    }'),
                 '@RUN@', 'rows[0].items', 'g.go(a)'),
    # The object is lent, and is the variable of a loop of the caller.
    'lent': (own(NEST, '') + 'func go(d: Deep, a: Act) {\n        ' + LOOP.replace('@OVER@', 'd.items') + '\n}\n',
             '@RUN@', 'rows[0].items', 'for d in g.rows { go(d, a) }'),
    # The change is made by a drop block that the function given runs.
    'givendrop': (own(ROWS, GIVEN) + 'object Ends {\n    var k: Int\n    init() { self.k = 0 }\n'
                  '    drop { @RUN@ }\n}\n', 'f()', 'rows', 'g.go(func() { val z = Ends() })'),
})
ROUTES = {'direct': 'a.act()', 'func': 'through()', 'object': 'named()'}
# The parameter `a` is not in reach of a function of its own.
NO_PARAM = ('given', 'givenlambda', 'givenglobal', 'givendrop')
COARSE = ('self', 'param', 'list', 'relay', 'fixed', 'lambda', 'view', 'nestview')
# A method that loops over its receiver, which is an interface value, and
# runs another method of the value through the global that holds it.
ISELF = '''interface Shown {
    func show()
    func change()
}
object Imp impl Shown {
    var rows: [Row]
    init() { self.rows = [Row(1), Row(2)] }
    func show() {
        for r in self.rows {
            @BODY@
        }
    }
    func change() { @OWN@ }
}
object Other impl Shown {
    var k: Int
    init() { self.k = 0 }
    func show() {}
    func change() {}
}
var g: @TYPE@ = Imp()
var o: @TYPE@ = Imp()
'''


def change(kind, place):
    if kind != 'whole':
        return f'{place}[0].{KINDS[kind][2]}'
    return f'{place} = [Row(3)]'


def write(shape, kind, route, target, order):
    field, first, _, read = KINDS[kind]
    root = 'g' if target == 'same' else 'o'
    if shape == 'iself':
        run = f'{root}.change()' if route == 'direct' else 'touch()'
        text = ISELF.replace('@TYPE@', 'Imp' if route == 'object' else 'Shown')
        text = text.replace('@OWN@', change(kind, 'self.rows'))
        text += f'func touch() {{ {root}.change() }}\n'
        head, call = HEAD.replace('@CHANGE@', ''), 'g.show()'
    else:
        text, run, path, call = SHAPES[shape]
        place = root + ('' if not path or path[0] == '[' else '.') + path
        head = HEAD.replace('@CHANGE@', change(kind, place))
        what = 'held.act()' if route == 'direct' and shape in NO_PARAM else ROUTES[route]
        run, text, call = (x.replace('@RUN@', what) for x in (run, text, call))
    body = [run, read] if order == 'after' else [read, run]
    text = text.replace('@BODY@', '\n            '.join(body))
    head = head.replace('@FIELD@', field).replace('@FIRST@', first)
    main = f'func main() {{\n    held = Grow()\n    val a: Act = pick(1)\n    {call}\n    println("end")\n}}\n'
    return head + text + main


def cells():
    for shape, kind, route, target, order in itertools.product(
            [*SHAPES, 'iself'], KINDS, [*ROUTES], ('same', 'other'), ('after', 'before')):
        # (A view of a list that changes is an error of every build, #2204.)
        if shape in ('fixed', 'view') and kind == 'whole':
            continue
        # (What the call keeps of a loop variable it is lent is another
        # matter: #4331.)
        if shape == 'lent' and (order == 'before' or kind != 'builder'):
            continue
        yield shape, kind, route, target, order


def codes(ironc, mode, path):
    r = subprocess.run([ironc, 'check', f'--borrow-check={mode}', path], capture_output=True, text=True, timeout=120)
    return sorted(set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr))) or (['?'] if r.returncode else [])


def one(ironc, work, cell):
    shape, kind, route, target, order = cell
    tag = '-'.join(cell)
    path = os.path.join(work, tag + '.iron')
    with open(path, 'w') as f:
        f.write(write(*cell))
    off, on, strict = (codes(ironc, m, path) for m in ('off', 'on', 'strict'))
    exe = os.path.join(work, tag + '.bin')
    bad = []
    if off or on != strict or on not in ([], ['E0377']):
        return cell, on, False, [f'off {off}, on {on}, strict {strict}']
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], cwd=work, capture_output=True,
                       text=True, timeout=300)
    if b.returncode:
        return cell, on, False, ['does not build: ' + (b.stdout + b.stderr)[-500:]]
    r = subprocess.run([exe], capture_output=True, text=True, errors='replace', timeout=60)
    os.unlink(exe)
    stops = r.returncode != 0
    if stops and not re.search('changed while a|in use was changed', r.stderr):
        bad.append(f'exit {r.returncode}: {r.stderr[-300:]}')
    nest = shape in ('nest', 'gnest', 'nestview')   # the list is a part of the outer element
    left = kind == 'whole' and route != 'object' and not nest
    if left and on:
        bad.append('refused: the manual leaves the list itself to the loop\'s run-time check')
    if stops and not on and not left:
        bad.append('accepted, and stops when it runs')
    coarse = route == 'direct' and order == 'after' and shape in COARSE or (shape == 'fixed' and route == 'direct')
    coarse = coarse or (shape == 'iself' and route == 'direct' and order == 'after')
    coarse = coarse or (shape in ('nest', 'nestview') and kind == 'whole' and route == 'direct')
    if on and order == 'before' and shape in NO_PARAM and route != 'object':
        bad.append('refused, and the loop is done with its variable')
    if on and kind == 'number':
        bad.append('refused for a number')
    elif on and target == 'other' and not coarse:
        bad.append('refused for another object')
    return cell, on, stops, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--stride', type=int, default=1)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    os.environ['IRON_OFFLINE'] = '1'
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    work = os.path.abspath(a.work)
    todo = [c for c in cells() if a.only in '-'.join(c)][::a.stride]
    with ThreadPoolExecutor(a.j) as pool:
        got = list(pool.map(lambda c: one(ironc, work, c), todo))
    fails = [('-'.join(c), b) for c, _, _, bad in got for b in bad]
    verdicts = {c: on for c, on, _, _ in got}
    for c, on in verdicts.items():
        ref = verdicts.get((c[0], c[1], 'object', c[3], c[4]))
        if on and c[3] == 'same' and ref == []:
            fails.append(('-'.join(c), 'refused, and accepted when the code names the function'))
    if fails:
        for tag, why in fails:
            print(f'FAIL {tag}: {why}')
        sys.exit(f'loop_other_name_matrix: {len(fails)} failures in {len(got)} programs')
    shutil.rmtree(work)
    stops = sum(s for _, _, s, _ in got)
    print(f'loop_other_name_matrix OK ({len(got)} programs: {sum(bool(o) for _, o, _, _ in got)} refused, '
          f'{stops} stop without the checker)')


if __name__ == '__main__':
    main()
