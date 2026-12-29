#!/usr/bin/env python3
"""A readonly implementor of a method the interface declares as changing its receiver (#2986).

The dispatcher of such a method is given the address of the interface value,
and the readonly method takes the object. What the object owns has to be kept
while the method runs: a function it calls may change, replace or release the
value where it lies.

One program for every combination of

  part    what the implementor owns
  change  the part is changed in place, the part is replaced, the interface
          value is replaced
  place   where the interface value lies: an element of a list, a global, a
          field of an object, behind a `shared` handle, beside a list of the
          implementor kept in columns, a `var` parameter

The method changes the value through the place and then reads its receiver.
Each program runs under valgrind: it prints what the receiver was when the
method was called and then what the change left there, or it stops with a message. It never reads freed memory,
and never prints anything else. The twin whose interface says `readonly`
is built too with --twin, and a cell where the two differ is printed.

  matrix.py IRONC WORK [-j N] [--twin] [--only TEXT]
"""
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

TEXT = 'long enough to lie on the heap'
# part: (type, value for i, in-place change of `self.part`, what reads it as an Int)
PARTS = {
    'objects': ('[Holder]', '[Holder({i}), Holder({i})]', 'for k in range(40) { self.part.push(Holder(k)) }',
                'self.part[0].num()'),
    'strings': ('[String]', '[text({i}), text({i})]', 'for k in range(40) { self.part.push(text(k)) }',
                'self.part[1].len() + {i} - {i}'),
    'numbers': ('[Int]', '[{i}, {i}]', 'for k in range(40) { self.part.push(k) }', 'self.part[1]'),
    'string': ('String', 'text({i})', 'self.part = text(7)', 'self.part.len()'),
    'map': ('Map[Int, String]', 'filled({i})', 'for k in range(40) { self.part.put(k + 9, text(k)) }',
            'self.part.get_or(1, "").len()'),
    'box': ('Box[Holder]', 'Box(Holder({i}))', 'self.part = Box(Holder(7))', 'self.part.unwrap().num()'),
    'handle': ('shared Holder', 'shared Holder({i})', 'self.part = shared Holder(7)', 'self.part.num()'),
    'dropped': ('Dropped', 'Dropped({i})', 'self.part = Dropped(7)', 'self.part.num()'),
    'nocopy': ('Token', 'Token({i})', 'self.part = Token(7)', 'self.part.num()'),
    'optional': ('[Int]?', '[{i}, {i}]', 'self.part = [7, 7, 7]', 'first(self.part)'),
    'array': ('[[Int]; 2]', '[[{i}], [{i}]]', 'for k in range(40) { self.part[1].push(k) }', 'self.part[1][0]'),
    'object': ('Outer', 'Outer({i})', 'for k in range(40) { self.part.hs.push(Holder(k)) }', 'self.part.hs[0].num()'),
}
# What shows that the part was changed in place, where the first element does not.
GROWN = {'objects': 'self.part.len()', 'strings': 'self.part.len()', 'numbers': 'self.part.len()',
         'map': 'self.part.len()', 'array': 'self.part[1].len()', 'object': 'self.part.hs.len()'}
LENGTH = {'objects': 42, 'strings': 42, 'numbers': 42, 'map': 41, 'array': 41, 'object': 41}
CHANGES = ('in_place', 'part', 'whole')
PLACES = {
    'element': ('var ts: [Taker] = [A(1), B(2)]', 'ts[0]'),
    'global': ('var ts: Taker = A(1)\nvar spare: Taker = B(2)', 'ts'),
    'field': ('object Home {\n    var t: Taker\n    init() { self.t = A(1) }\n}\nvar ts: Home = Home()\n'
              'var spare: Taker = B(2)', 'ts.t'),
    'shared': ('var ts: shared Home = shared Home()\nobject Home {\n    var t: Taker\n    init() { self.t = A(1) }\n}\n'
               'var spare: Taker = B(2)', 'ts.t'),
    # (a list of the implementor kept in columns gives the interface's list
    # the same layout: the receiver is a row of it)
    'columns': ('var rows: [A, layout: soa] = [A(3)]\nvar ts: [Taker] = [A(1), B(2)]', 'ts[0]'),
    'param': ('var ts: [Taker] = [A(1), B(2)]', 'ts[0]'),
}


def program(part, change, place, sig=''):
    t, value, inplace, read = PARTS[part]
    decl, at = PLACES[place]
    v = lambda i: value.replace('{i}', str(i))
    grow = inplace if change == 'in_place' else 'self.part = ' + v(7)
    alter = f'{at} = A(7)' if change == 'whole' else f'{at}.grow()'
    call = f'println("{{{at}.take()}}")'
    after = read.replace('{i}', '0')
    if change == 'in_place' and part in GROWN: after = GROWN[part]
    helper = ''
    if place == 'param':
        helper = 'func through(var t: Taker) { println("{t.take()}") }\n'
        call = f'through({at})'
    return f'''func text(i: Int) -> String {{
    var s = "{TEXT}"
    for k in range(i) {{ s = s + "+" }}
    return s
}}
func filled(i: Int) -> Map[Int, String] {{
    var m: Map[Int, String] = Map()
    m.put(1, text(i))
    return m
}}
func first(xs: [Int]?) -> Int {{
    if xs != null {{ return xs[0] }}
    return -1
}}
object Holder {{
    var note: String
    init(i: Int) {{ self.note = text(i) }}
    readonly func num() -> Int {{ return self.note.len() }}
}}
object Outer {{
    var hs: [Holder]
    init(i: Int) {{ self.hs = [Holder(i)] }}
}}
object Dropped {{
    var note: String
    init(i: Int) {{ self.note = text(i) }}
    readonly func num() -> Int {{ return self.note.len() }}
    drop {{ drops += 1 }}
}}
var drops: Int = 0
nocopy object Token {{
    var note: String
    init(i: Int) {{ self.note = text(i) }}
    readonly func num() -> Int {{ return self.note.len() }}
}}
interface Taker {{
    {sig}func take() -> Int
    func grow()
    readonly func now() -> Int
}}
object A impl Taker {{
    var part: {t}
    init(i: Int) {{ self.part = {v('i')} }}
    readonly func take() -> Int {{
        alter()
        return {read.replace('{i}', '0')}
    }}
    func grow() {{ {grow} }}
    readonly func now() -> Int {{ return {after} }}
}}
object B impl Taker {{
    var k: Int
    init(k: Int) {{ self.k = k }}
    {sig}func take() -> Int {{ return self.k }}
    func grow() {{ self.k += 1 }}
    readonly func now() -> Int {{ return self.k }}
}}
{decl}
func alter() {{ {alter} }}
{helper}func main() {{
    {call}
    println("{{{at}.now()}}")
}}
'''


def want(part, change):
    number = part in ('numbers', 'optional', 'array')
    before = 1 if number else len(TEXT) + 1
    after = 7 if number else len(TEXT) + 7
    if change == 'in_place':
        after = LENGTH.get(part, after)
    return f'{before} {after}'


def run(args):
    ironc, work, name, src = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', './p.bin'], cwd=d, capture_output=True, text=True, timeout=300)
    if b.returncode != 0 or not os.path.exists(os.path.join(d, 'p.bin')):
        return 'BUILD ' + (b.stderr or b.stdout)[:600]
    r = subprocess.run(['valgrind', '-q', '--error-exitcode=99', './p.bin'], cwd=d, capture_output=True, text=True,
                       timeout=300)
    if '== Invalid' in r.stderr or 'uninitialised' in r.stderr or r.returncode == 99:
        return 'INVALID'
    if r.returncode == 0:
        return 'prints ' + ' '.join(r.stdout.split())
    first = next((l for l in r.stderr.splitlines() if l.startswith('iron: ')), None)
    return 'stops' if first else f'DIED {r.returncode} {r.stderr[:300]}'


def main():
    argv = sys.argv[1:]
    jobs = int(argv[argv.index('-j') + 1]) if '-j' in argv else 4
    only = argv[argv.index('--only') + 1] if '--only' in argv else ''
    twin = '--twin' in argv
    ironc, work = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    cells = [(p, c, l) for p in PARTS for c in CHANGES for l in PLACES if only in f'{p}-{c}-{l}']
    todo = [(ironc, work, '-'.join(c), program(*c)) for c in cells]
    if twin:
        todo += [(ironc, work, '-'.join(c) + '-twin', program(*c, sig='readonly ')) for c in cells]
    with ThreadPoolExecutor(jobs) as ex:
        got = list(ex.map(run, todo))
    bad = 0
    count = {}
    for i, c in enumerate(cells):
        g = got[i]
        ok = g == 'stops' or g == 'prints ' + want(c[0], c[1])
        count[g.split(' ')[0]] = count.get(g.split(' ')[0], 0) + 1
        note = ''
        if twin and got[len(cells) + i] != g:
            note = '   twin: ' + got[len(cells) + i]
        if not ok or note:
            bad += not ok
            print(('FAIL ' if not ok else 'differs ') + '-'.join(c) + ': ' + g + note)
    print(' '.join(f'{k}={v}' for k, v in sorted(count.items())))
    print('iface_readonly_implementor FAILED' if bad else f'iface_readonly_implementor OK ({len(cells)} programs)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
