#!/usr/bin/env python3
"""A round under a method of its own element reads what the method wrote, whatever the layout (#2490).

A method that changes its receiver runs on an element of a list of
interface values, loops over that list and, in each round, writes no more
than a number of the receiver. The variable of the round of its own element
is the element (#2473): it reads the number as the method left it. Before,
an implementor that lies in the interface value was read out of a copy made
when the round started, and one kept in its column where it lies, so the
program printed another number by the size of the object.

One program for every combination of

  write   how the number is written: a field of the receiver, a field of an
          object, an element of an array of fixed size or an optional that
          lies in it, another method of the receiver, a function that is
          given the receiver, a part of it or the number as a `var`
          parameter, a pointer to it
  read    how the round reads its variable: narrowed by `is`, in an arm of a
          type match, through a method of the interface, a second loop over
          the list inside the round
  list    a list in a global or in a field of a global object; an array of
          fixed size and a bounded vector, whose loop reads a copy of the
          whole array: the variable reads the number as it was
  layout  `small`: the implementor lies in the value; `large`: it is kept in
          its column; `only`: it is large and the only one constructed

The same for an interface value lent by value to a function that writes the
number of the implementor it was lent, through a `var` parameter: the
parameter reads the value as it was (#2891), whatever place it was read
from (a list, an array, a bounded vector, a global, a field, an optional).

Each prints the number the model says, in every layout; the programs run
under valgrind.

  round_matrix.py IRONC WORK [--only A,B] [--flags F] [-j N] [--no-vg]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PAD = 'abcdefghijklmn'

# write: (statement of the round, functions, what reads the number)
WRITES = {
    'field': ('self.s += 100', '', 's'),
    'object': ('self.pos.x += 100', '', 'pos.x'),
    'array': ('self.arr[1] += 100', '', 'arr[1]'),
    'method': ('self.add()', '', 's'),
    'given': ('give(self)', 'func give(var q: Square) { q.s += 100 }\n', 's'),
    'part': ('move(self.pos)', 'func move(var p: Pos) { p.x += 100 }\n', 'pos.x'),
    'number': ('inc(self.s)', 'func inc(var n: Int) { n += 100 }\n', 's'),
    'flag': ('self.on = not self.on\n            if self.on { self.s += 100 }\n            else { self.s += 100 }', '', 's'),
}
READS = {
    'is': 'if x is Square { t += x.@ }',
    'match': 'match x {\n                Square(q) -> { t += q.@ }\n                else -> {}\n            }',
    'method': 't += x.value()',
    'inner': 'for y in LIST { if y is Square { t += y.@ } }',
}
LISTS = {
    'global': ('var xs: [Shape] = [Square(1), OTHER]\n', 'xs', '', 'xs[0].sweep()'),
    'fixed': ('var xs: [Shape; 2] = [Square(1), OTHER]\n', 'xs', '', 'xs[0].sweep()'),
    'bounded': ('var xs: [Shape; <=4] = [Square(1), OTHER]\n', 'xs', '', 'xs[0].sweep()'),
    'field': ('object Store {\n    var xs: [Shape]\n    init() { self.xs = [Square(1), OTHER] }\n}\n'
              'var store: Store = Store()\n', 'store.xs', '', 'store.xs[0].sweep()'),
}


def program(write, read, lst, layout):
    stmt, funcs, field = WRITES[write]
    decl, name, _, call = LISTS[lst]
    pad = '' if layout == 'small' else ''.join(f'    var {c}: Int\n' for c in PAD)
    ini = '' if layout == 'small' else ''.join(f'        self.{c} = 0\n' for c in PAD)
    other = 'Square(3)' if layout == 'only' else 'Dot(2)'
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
object Pos {{
    var x: Int
    init(x: Int) {{ self.x = x }}
}}
interface Shape {{
    readonly func value() -> Int
    func sweep()
}}
object Dot impl Shape {{
    var tag: String
    init(s: Int) {{ self.tag = name(s) }}
    readonly func value() -> Int {{ return 0 }}
    func sweep() {{ self.tag = name(77) }}
}}
object Square impl Shape {{
    var s: Int
    var pos: Pos
    var arr: [Int; 2]
    var on: Bool
{pad}    init(s: Int) {{
        self.s = s
        self.pos = Pos(s)
        self.arr = [s, s]
        self.on = false
{ini}    }}
    readonly func value() -> Int {{ return self.{field} }}
    func add() {{ self.s += 100 }}
    func sweep() {{
        var t = 0
        for x in {name} {{
            {stmt}
            {READS[read].replace('@', field).replace('LIST', name)}
        }}
        println("{{t}} {{self.{field}}}")
    }}
}}
{funcs}{decl.replace('OTHER', other)}func main() {{ {call} }}
'''


# place: (declaration, the place, the call that runs the method)
PLACES = {
    'global': ('var g: Shape = Square(1)\n', 'g', 'g.sweep()'),
    'field': ('object Holder {\n    var shape: Shape\n    init() { self.shape = Square(1) }\n}\n'
              'var h: Holder = Holder()\n', 'h.shape', 'h.shape.sweep()'),
    'elem': ('var xs: [Shape] = [Square(1), Square(5)]\n', 'xs[0]', 'xs[0].sweep()'),
    'fixed': ('var xs: [Shape; 2] = [Square(1), Square(5)]\n', 'xs[0]', 'xs[0].sweep()'),
    'bounded': ('var xs: [Shape; <=4] = [Square(1), Square(5)]\n', 'xs[0]', 'xs[0].sweep()'),
}


def lent_program(write, place, layout):
    stmt, funcs, field = WRITES[write]
    decl, name, call = PLACES[place]
    src = program(write, 'is', 'global', layout)
    body = src[src.index('        for x in xs {'):src.index('        println("{t}')]
    src = src.replace(body, f'        t = look({name}, self)\n')
    src = src[:src.index('var xs: [Shape]')]
    spare = '' if layout == 'only' else 'var spare: Shape = Dot(2)\n'
    look = (f'func look(s: Shape, var q: Square) -> Int {{\n    {stmt.replace("self", "q")}\n'
            f'    if s is Square {{ return s.{field} }}\n    return 0\n}}\n')
    return src + look + decl + spare + f'func main() {{ {call} }}\n'


def model(read, lst, layout):
    """The rounds: the first element is the receiver, 1 before; 101 after
    the first write, 201 after the second."""
    if read == 'lent':
        return '1 101'
    other = 3 if layout == 'only' else 0
    if lst in ('fixed', 'bounded') and read != 'inner':
        return f'{1 + other} 201'
    t = (101 + other) + (201 + other) if read == 'inner' else 101 + other
    return f'{t} 201'


def run_one(ironc, work, case, flags, vg):
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(lent_program(case[0], case[2], case[3]) if case[1] == 'lent' else program(*case))
    exe = os.path.join(work, tag + '.bin')
    p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe] + flags, capture_output=True, text=True,
                       timeout=900, cwd=work)
    if p.returncode != 0:
        msg = (p.stdout + p.stderr).strip().splitlines()
        return case, 'does not build: ' + next((l for l in msg if 'error' in l), msg[-1] if msg else '?')[:160]
    cmd = (['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
            '--errors-for-leak-kinds=definite'] if vg else []) + [exe]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=900, cwd=work)
    os.remove(exe)
    want = model(*case[1:])
    if p.returncode != 0 or p.stdout.strip() != want:
        return case, f'exit {p.returncode}, prints {p.stdout.strip()!r}, not {want!r} {p.stderr.strip()[:300]}'
    return case, None


def main():
    a = sys.argv[1:]
    ironc, work = os.path.abspath(a[0]), os.path.abspath(a[1])
    only, flags, jobs, vg = [], [], 4, True
    i = 2
    while i < len(a):
        if a[i] == '--only': only = a[i + 1].split(','); i += 2
        elif a[i] == '--flags': flags = a[i + 1].split(); i += 2
        elif a[i] == '-j': jobs = int(a[i + 1]); i += 2
        elif a[i] == '--no-vg': vg = False; i += 1
        else: raise SystemExit('bad argument ' + a[i])
    os.makedirs(work, exist_ok=True)
    cases = [(w, r, l, y) for w in WRITES for r in READS for l in LISTS for y in ('small', 'large', 'only')]
    cases += [(w, 'lent', p, y) for w in WRITES for p in PLACES for y in ('small', 'large', 'only')]
    cases = [c for c in cases if all(o in c for o in only)]
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        bad = [r for r in ex.map(lambda c: run_one(ironc, work, c, flags, vg), cases) if r[1]]
    for case, why in bad:
        print('_'.join(case) + ': ' + why)
    if bad or not cases:
        print(f'iface_layout_round_matrix FAILED ({len(bad)} of {len(cases)})')
        return 1
    print(f'iface_layout_round_matrix OK ({len(cases)} programs)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
