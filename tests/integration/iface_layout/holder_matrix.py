#!/usr/bin/env python3
"""A value that holds an interface value, read after a number of the implementor changed (#2972, #2490).

A value given to a call, or read by the round of a loop, is read as it was
when the call or the round started. An implementor that lies in the
interface value is copied with it; a large one lies in a cell behind it,
and only the keep of the call or the round copies the cell. The passes that
take a keep out asked whether something may be released, so where no more
than a number was written the cell was read as it is.

Part one: one program, in both layouts, for every combination of

  reader  an object, an array of fixed size and an object in a field given
          by value; a loop over a list of objects, over a list of arrays,
          over a view; a stage over a list of objects
  kind    what the implementor holds beside its number: nothing, a String,
          a list, a lock, a part with a `drop` block, a `nocopy` object
  write   the number is assigned through a `var` parameter, by a method, or
          by a method given the `var` parameter

Every program prints the number as it was and then as it is.

Part two: what a function does with the `var` parameter it is given while
the value is read. A copy does not copy a list, so one that writes inside a
list, a map or a part that holds one stops the program; one that changes a
number, itself or through what it calls, does not. (The reader looks a key
up, so the keep of the value is there on every row.)

  holder_matrix.py IRONC WORK [--flags F] [-j N] [--vg] [--all]
"""
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

LAYOUTS = ('inline', 'cell')
TEXT = 'long enough for the heap'
KINDS = {
    'num': ('', ''),
    'str': ('    var t: String\n', '        self.t = "part number {s} %s"\n' % TEXT),
    'list': ('    var t: [Int]\n', '        self.t = [s]\n'),
    'lock': ('    var t: Mutex[Int]\n', '        self.t = Mutex(7)\n'),
    'drop': ('    var t: Dropped\n', '        self.t = Dropped(s)\n'),
    'nocopy': ('    var t: Token\n', '        self.t = Token(s)\n'),
}
WRITES = {'assign': 'q.s = 101', 'method': 'q.set()', 'function': 'put(q)'}
# reader: (a statement of a method of the element, the declarations, the place it is called on)
READERS = {
    'object': ('t = look(hs[0], self)', 'func look(h: Holder, var q: Square) -> Int {\n    @\n    return read(h.shape)\n}\n',
               'hs[0].shape'),
    'field': ('t = look(gs[0].h, self)', 'func look(h: Holder, var q: Square) -> Int {\n    @\n    return read(h.shape)\n}\n',
              'gs[0].h.shape'),
    'array': ('t = look(fs, self)', 'func look(a: [Shape; 2], var q: Square) -> Int {\n    @\n    return read(a[0])\n}\n',
              'fs[0]'),
    'loop': ('for h in hs {\n            change(self)\n            t += read(h.shape)\n        }', '', 'hs[0].shape'),
    'nested': ('for r in rows {\n            change(self)\n            for x in r { t += read(x) }\n        }', '',
               'rows[0][0]'),
    'view': ('for x in fs.view() {\n            change(self)\n            t += read(x)\n        }', '', 'fs[0]'),
    'stage': ('val ts = hs.map(func(h) -> Int {\n            change(self)\n            return read(h.shape)\n        })\n'
              '        t = ts[0]', '', 'hs[0].shape'),
}
PLACES = {'hs': 'var hs: [Holder] = [Holder(1), Holder(0)]\n', 'gs': 'var gs: [Outer] = [Outer(1)]\n',
          'fs': 'var fs: [Shape; 2] = [Square(1), Square(0)]\n',
          'rows': 'var rows: [[Shape; 2]] = [[Square(1), Square(0)], [Square(0), Square(0)]]\n'}


def pad(layout):
    if layout == 'inline':
        return '', ''
    return (''.join(f'    var p{i}: Int\n' for i in range(16)), ''.join(f'        self.p{i} = 0\n' for i in range(16)))


def open_cell(reader, kind):
    """The issue that holds a cell whose layouts differ, or None: a large
    implementor with a `nocopy` part is read where it lies."""
    return '#2971' if kind == 'nocopy' else None


def program(reader, kind, write, layout):
    field, ini = KINDS[kind]
    big, bigini = pad(layout)
    stmt, decl, place = READERS[reader]
    root = place.split('[')[0].split('.')[0]
    return f'''object Dropped {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    drop {{ dropped += 1 }}
}}
var dropped: Int = 0
nocopy object Token {{
    var n: Int
    init(n: Int) {{ self.n = n }}
}}
interface Shape {{
    func run()
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    func run() {{ self.n += 1 }}
}}
object Square impl Shape {{
    var s: Int
{field}{big}    init(s: Int) {{
        self.s = s
{ini}{bigini}    }}
    func set() {{ self.s = 101 }}
    func run() {{
        var t = 0
        {stmt}
        println("{{t}} {{self.s}}")
    }}
}}
object Holder {{
    var shape: Shape
    init(i: Int) {{ self.shape = Square(i) }}
}}
object Outer {{
    var h: Holder
    init(i: Int) {{ self.h = Holder(i) }}
}}
func put(var q: Square) {{ q.s = 101 }}
func change(var q: Square) {{ {WRITES[write]} }}
func read(s: Shape) -> Int {{
    if s is Square {{ return s.s }}
    return 0
}}
{decl.replace('@', WRITES[write])}var spare: Shape = Dot(2)
{PLACES[root]}func main() {{ {place}.run() }}
'''


STOP = 'iron: a value that is in use was changed'
PINNED = 'iron: list changed while a pointer to one of its elements'
# what the function does with `q`: (statement, None: it goes on, or how it stops)
CHANGES = {
    'number': ('q.s = 101', None),
    'number_function': ('put(q)', None),
    'number_method': ('q.set()', None),
    'number_twice_removed': ('put2(q)', None),
    'push': ('q.hist.push(3)', STOP),
    'element': ('q.hist[0] = 9', STOP),
    'clear': ('q.hist.clear()', STOP),
    'loop': ('for i in range(q.hist.len()) { q.hist[i] = 5 }', STOP),
    'element_given': ('inc(q.hist[0])', STOP),
    'function': ('grow(q)', STOP),
    'recursion': ('rec(q, 3)', STOP),
    'method': ('q.more()', STOP),
    'part_push': ('q.part.hist.push(4)', STOP),
    'part_element': ('q.part.hist[0] = 4', STOP),
    'row_push': ('q.rows[1].push(8)', STOP),
    'map_put': ('q.m.put(1, 99)', STOP),
    'view_mut': ('val v = q.hist.view_mut()\n    v[0] = 77', STOP),
    'list_replaced': ('q.hist = [7, 8, 9]', PINNED),
    'object_replaced': ('q = Square(50)', PINNED),
    'part_replaced': ('q.part = Part(9)', PINNED),
}


def change_program(change, layout):
    big, bigini = pad(layout)
    return f'''object Part {{
    var n: Int
    var hist: [Int]
    init(n: Int) {{
        self.n = n
        self.hist = [n]
    }}
}}
interface Shape {{
    func run()
}}
object Dot impl Shape {{
    var n: Int
    init(n: Int) {{ self.n = n }}
    func run() {{ self.n += 1 }}
}}
object Square impl Shape {{
    var s: Int
    var hist: [Int]
    var part: Part
    var rows: [[Int]; 2]
    var m: Map[Int, Int]
{big}    init(s: Int) {{
        self.s = s
        self.hist = [s]
        self.part = Part(s)
        self.rows = [[s], [s]]
        self.m = Map()
        self.m.put(1, s)
{bigini}    }}
    func more() {{ self.hist.push(4) }}
    func set() {{ self.s = 101 }}
    func run() {{ println("{{look(xs[0], self)}} {{self.s}}") }}
}}
func put(var q: Square) {{ q.s = 101 }}
func put2(var q: Square) {{ put(q) }}
func grow(var q: Square) {{ q.hist.push(6) }}
func inc(var n: Int) {{ n = n + 1 }}
func rec(var q: Square, k: Int) {{
    if k == 0 {{ q.hist.push(1) }} else {{ rec(q, k - 1) }}
}}
func read(s: Shape) -> Int {{
    if s is Square {{
        return s.s * 10000 + s.hist.len() * 1000 + s.hist[0] * 100 + s.part.hist.len() * 10 + s.rows[1].len() + s.m.get_or(2, 0)
    }}
    return 0
}}
func look(s: Shape, var q: Square) -> Int {{
    {CHANGES[change][0]}
    return read(s)
}}
var spare: Shape = Dot(2)
var xs: [Shape] = [Square(1), Square(5)]
func main() {{ xs[0].run() }}
'''


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        sys.exit(__doc__)
    ironc, work = os.path.abspath(a[0]), os.path.abspath(a[1])
    flags = a[a.index('--flags') + 1].split() if '--flags' in a else []
    jobs = int(a[a.index('-j') + 1]) if '-j' in a else 4
    vg = '--vg' in a
    os.makedirs(work, exist_ok=True)

    def run(cell):
        name, text = cell
        src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name)
        with open(src, 'w') as f:
            f.write(text)
        b = subprocess.run([ironc, 'build', *flags, src, '-o', exe], capture_output=True, text=True, timeout=300, cwd=work)
        if b.returncode != 0:
            return name, 'BUILD ' + (b.stdout + b.stderr)[:600]
        cmd = [exe]
        if vg:
            cmd = ['valgrind', '-q', '--error-exitcode=99', '--leak-check=no', exe]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, cwd=work)
        if r.returncode == 99:
            return name, 'VALGRIND ' + r.stderr[:600]
        if r.returncode == 0:
            return name, r.stdout.strip()
        return name, next((l for l in r.stderr.split('\n') if l.startswith('iron:')), f'exit {r.returncode}')

    cells = {}
    for reader in READERS:
        for kind in KINDS:
            for write in WRITES:
                for layout in LAYOUTS:
                    cells[f'{reader}_{kind}_{write}_{layout}'] = program(reader, kind, write, layout)
    for change in CHANGES:
        for layout in LAYOUTS:
            cells[f'change_{change}_{layout}'] = change_program(change, layout)
    with ThreadPoolExecutor(jobs) as pool:
        got = dict(pool.map(run, cells.items()))

    bad = held = 0
    for reader in READERS:
        for kind in KINDS:
            issue = open_cell(reader, kind)
            same = []
            for write in WRITES:
                one, two = (got[f'{reader}_{kind}_{write}_{l}'] for l in LAYOUTS)
                same.append(one == two)
                held += issue is not None
                if '--all' in a:
                    print(reader, kind, write, repr(one), repr(two))
                if issue is None and (one, two) != ('1 101', '1 101'):
                    bad += 1
                    print(f'WRONG {reader} {kind} {write}: in the value {one!r}, in a cell {two!r}, expected 1 101')
                if one.startswith(('BUILD', 'VALGRIND')) or two.startswith(('BUILD', 'VALGRIND')):
                    bad += issue is not None
                    if issue:
                        print(f'WRONG {reader} {kind} {write}: {one!r}, {two!r}')
            if issue and all(same):
                bad += 1
                print(f'CLOSED {reader} {kind}: the layouts agree, take the cell out of open_cell ({issue})')
    for change, (_, how) in CHANGES.items():
        for layout in LAYOUTS:
            g = got[f'change_{change}_{layout}']
            ok = g == '11111 101' if how is None else g.startswith(how)
            if '--all' in a:
                print('change', change, layout, repr(g))
            if not ok:
                bad += 1
                print(f'WRONG change {change} {layout}: {g!r}, expected {how or "11111 101"!r}')
    n = len(cells)
    if bad:
        print(f'iface_layout_holder_matrix FAILED: {bad} of {n} programs')
        return 1
    print(f'iface_layout_holder_matrix OK ({n} programs, {held * 2} held by an open issue)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
