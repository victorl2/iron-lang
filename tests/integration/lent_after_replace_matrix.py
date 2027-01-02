#!/usr/bin/env python3
"""The variable of a `for` loop, or a part of it, is handed to an operation
after the round replaced its element (#2517).

The round keeps the value it started with; the element holds another one.
What the operation is lent is the kept value, so it may change or replace
the one in the element as it likes, and a value it replaces there is
released at once. Where the element was not replaced the same change
touches what the operation reads, and the program stops.

Every program is built without the borrow checker (which refuses the
replacement under the loop) and its output compared with what the program
says, under valgrind where there is one.

usage: lent_after_replace_matrix.py <ironc> <workdir> [-j N] [--only TEXT]
"""
import argparse
import concurrent.futures
import itertools
import os
import shutil
import subprocess
import sys

TYPES = '''nocopy object Token {{
    var n: Int
    init(n: Int) {{ self.n = n }}
{drop}
    func set(i: Int) {{ self.n = i }}
}}
interface Shape {{
    readonly func area() -> Int
    func renew(i: Int)
    func tweak(i: Int)
}}
object Small impl Shape {{
    var tok: Token
{fields}
    init(i: Int) {{
        self.tok = Token(i)
{init}
    }}
    readonly func area() -> Int {{ return self.tok.n{area} }}
    func renew(i: Int) {{
        self.tok = Token(i)
{renew}
    }}
    func tweak(i: Int) {{ self.tok.set(i) }}
}}
object Other impl Shape {{
    var k: Int
    init(i: Int) {{ self.k = i }}
    readonly func area() -> Int {{ return self.k }}
    func renew(i: Int) {{ self.k = i }}
    func tweak(i: Int) {{ self.k = i }}
}}
object Row {{
    var s: Shape
    var k: Int
    init(i: Int) {{
        self.s = Small(i)
        self.k = i
    }}
}}
object Node {{
    var s: Shape
    init(i: Int) {{ self.s = Small(i) }}
}}
object Holder impl Shape {{
    var h: shared Node
    init(h: shared Node) {{ self.h = h }}
    readonly func area() -> Int {{ return 0 }}
    func renew(i: Int) {{ }}
    func tweak(i: Int) {{ }}
}}
object Cell {{
    var h: shared Node
    init(h: shared Node) {{ self.h = h }}
}}
object Box2 {{
    var l: [Shape]
    init() {{ self.l = [] }}
}}
'''
TAKER = '''object Taker {
    var z: Int
    init() { self.z = 0 }
    func take(a: Shape) -> Int { return use(a) + self.z }
}
'''
DROP = '    drop { println("drop {self.n}") }'
ZEROS = ', '.join(['0'] * 12)
OWN_INIT = '''        self.l = [i, i]
        self.t = "a string that is too long to lie in the value {i}"'''
# name: has a drop block, fields, init, area, renew
OWNS = {
    'inline': (True, '', '', '', ''),
    'cell': (True, '    var p: [Int; 12]', '        self.p = [%s]' % ZEROS, '', ''),
    'lists': (True, '    var l: [Int]\n    var t: String', OWN_INIT, ' + self.l[1] - self.l[0] + self.t.len() * 0', OWN_INIT),
    'nodrop': (False, '', '', '', ''),
}
# name: declaration, fill, list, the shape in the element, type of the
# operand, operand, how its area is read
PLACES = {
    'list': ('var xs: [Shape] = []', 'xs.push(Small(1))', 'xs', 'xs[0]', 'Shape', 's', 'a.area()'),
    'list_field': ('var b: Box2 = Box2()', 'b.l.push(Small(1))', 'b.l', 'b.l[0]', 'Shape', 's', 'a.area()'),
    'optional': ('var xs: [Shape?] = []', 'xs.push(Small(1))', 'xs', 'xs[0]', 'Shape?', 's', 'area_of(a)'),
    'narrowed': ('var xs: [Shape?] = []', 'xs.push(Small(1))', 'xs', 'xs[0]', 'Shape', 's', 'a.area()'),
    'part': ('var xs: [Row] = []', 'xs.push(Row(1))', 'xs', 'xs[0].s', 'Shape', 's.s', 'a.area()'),
    'object': ('var xs: [Row] = []', 'xs.push(Row(1))', 'xs', 'xs[0].s', 'Row', 's', 'a.s.area()'),
    'array': ('var xs: [Shape; 1] = [Small(1)]', '', 'xs', 'xs[0]', 'Shape', 's', 'a.area()'),
    'array_part': ('var xs: [Row; 1] = [Row(1)]', '', 'xs', 'xs[0].s', 'Shape', 's.s', 'a.area()'),
    'array_object': ('var xs: [Row; 1] = [Row(1)]', '', 'xs', 'xs[0].s', 'Row', 's', 'a.s.area()'),
}
# What the element names behind a handle stays where it is when the element
# is replaced, and other code can reach it: a change of it is a change of
# what the operation reads, whatever the round did (the program stops).
NODE = 'var node: shared Node = shared Node(1)\n'
SHARED = {
    'handle': (NODE + 'var xs: [Shape] = []', 'xs.push(Holder(node))', 'xs', 'node.s', 'Shape', 's.h.s', 'a.area()'),
    'handle_optional': (NODE + 'var xs: [Shape?] = []', 'xs.push(Holder(node))', 'xs', 'node.s', 'Shape', 's.h.s',
                        'a.area()'),
    'handle_object': (NODE + 'var xs: [Cell] = []', 'xs.push(Cell(node))', 'xs', 'node.s', 'Shape', 's.h.s', 'a.area()'),
}
PLACES.update(SHARED)
FIRST = ('kept', 'same', 'twice')       # what the round did with its element
ACTS = ('renew', 'tweak', 'replace')    # what the operation does with it
WAYS = {'call': 'use(%s)', 'method': 't.take(%s)', 'lambda': 'f(%s)'}

# Cells that may stop although nothing read is changed, each with its issue.
KNOWN = {
    # Nothing in the element owns anything, so no release of it is written
    # and nothing tells the round that its element was replaced. (A list of
    # interface values keeps such a round all the same, #2516.)
    (place, first, act, 'nodrop'): '#4259'
    for place in PLACES if place not in ('list', 'list_field', 'array') and place not in SHARED
    for first in ('same', 'twice') for act in ('renew', 'tweak')
}


def program(place, first, act, own, way):
    decl, fill, over, shape, kind, operand, area = PLACES[place]
    drop, fields, init, more, renew = OWNS[own]
    out = [TYPES.format(drop=DROP if drop else '', fields=fields, init=init, area=more, renew=renew), decl]
    optional = '?' in decl
    if optional:
        out.append('func area_of(a: Shape?) -> Int {\n    if a != null { return a.area() }\n    return 0\n}')
        out.append('func change(var a: Shape?) {\n    if a != null { a.%s(90) }\n}' % (act if act != 'replace' else 'renew'))
    puts = {'kept': [], 'same': ['%s = Small(50)'], 'twice': ['%s = Other(51)', '%s = Small(50)']}[first]
    if place in SHARED:
        new = 'Cell(shared Node(50))' if place == 'handle_object' else 'Holder(shared Node(50))'
        puts = [] if first == 'kept' else ['xs[0] = ' + new] * (1 if first == 'same' else 2)
    out.append('func put() {\n    println("put")\n%s}' % ''.join('    %s\n' % (p % shape if '%' in p else p) for p in puts))
    if act == 'replace':
        does = '%s = Small(90)' % shape
    else:
        does = 'change(%s)' % shape if optional and place not in SHARED else '%s.%s(90)' % (shape, act)
    body = '    println("before")\n    %s\n    println("after")\n    return %s\n' % (does, area)
    out.append('func use(a: %s) -> Int {\n%s}' % (kind, body))
    if kind == 'Shape':
        out.append(TAKER)
    call = 'println("got {%s}")' % (WAYS[way] % operand)
    if place in SHARED and place != 'handle_object':
        call = 'if s is Holder { %s }' % call
    if place == 'narrowed':
        call = 'if s != null { %s }' % call
    out.append('func main() {\n    %s\n    var t = Taker()\n    val f = func(a: Shape) -> Int { return use(a) }\n'
               '    for s in %s {\n        put()\n        %s\n    }\n    println("end")\n}\n' % (fill, over, call)
               if kind == 'Shape' else
               'func main() {\n    %s\n    for s in %s {\n        put()\n        %s\n    }\n    println("end")\n}\n'
               % (fill, over, call))
    return '\n'.join(out)


def expected(place, first, act, drop):
    """The lines the program prints; None when it must stop."""
    if place in SHARED:
        return None
    if first == 'kept' and act != 'replace':
        return None
    lines = ['put', 'before']
    if first != 'kept' and act in ('renew', 'replace'):
        lines.append('drop 50')
    lines += ['after', 'got 1', 'drop 1', 'end', 'drop 90']
    return [ln for ln in lines if drop or not ln.startswith('drop')]


def cells():
    for place, first, act, own in itertools.product(PLACES, FIRST, ACTS, OWNS):
        # (an object whose part is released under the operation stops: the
        # operation reads that part, and nothing parks it for it)
        if first == 'kept' and act == 'replace' and 'object' in place:
            continue
        # (a part that is replaced there as a whole is parked for the
        # operation where it is held by its place, and its release stops the
        # program only when it has a `drop` block to run)
        if place in SHARED and act == 'replace' and (place == 'handle_object' or not OWNS[own][0]):
            continue
        for way in WAYS:
            if way != 'call' and (PLACES[place][4] != 'Shape' or own not in ('inline', 'lists') or first == 'twice'):
                continue
            yield place, first, act, own, way


def run(job):
    ironc, work, valgrind, cell = job
    place, first, act, own, way = cell
    name = '_'.join(cell)
    source, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + ('.exe' if os.name == 'nt' else ''))
    with open(source, 'w') as f:
        f.write(program(*cell))
    built = subprocess.run([ironc, 'build', '--borrow-check=off', source, '-o', exe], cwd=work,
                           capture_output=True, text=True)
    if built.returncode or not os.path.exists(exe):
        return name, 'does not build: ' + (built.stdout + built.stderr)[:600]
    want = expected(place, first, act, OWNS[own][0])
    known = (place, first, act, own) in KNOWN
    checked = valgrind and want is not None and not known
    ran = subprocess.run((['valgrind', '-q', '--error-exitcode=99', '--leak-check=full'] if checked else []) + [exe],
                         cwd=work, capture_output=True, text=True)
    os.remove(exe)
    got = ran.stdout.split('\n')[:-1]
    stopped = ran.returncode != 0 and 'in use' in ran.stderr
    if want is None:
        return name, None if stopped else 'must stop, exit %d: %s' % (ran.returncode, got)
    # (a listed cell may also be right by now: its issue is worked on apart
    # from this test)
    if known and stopped:
        return name, None
    if ran.returncode or got != want:
        return name, 'exit %d\n  want %s\n  got  %s\n  %s' % (ran.returncode, want, got, ran.stderr[:600])
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '2')))
    ap.add_argument('--only', default='')
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    valgrind = shutil.which('valgrind')
    jobs = [(os.path.abspath(a.ironc), work, valgrind, c) for c in cells() if a.only in '_'.join(c)]
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        for name, wrong in pool.map(run, jobs):
            if wrong:
                bad += 1
                print('FAIL %s: %s' % (name, wrong))
    print('%d programs, %d wrong%s' % (len(jobs), bad, '' if valgrind else ' (without valgrind)'))
    if bad == 0:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if bad or not jobs else 0


if __name__ == '__main__':
    sys.exit(main())
