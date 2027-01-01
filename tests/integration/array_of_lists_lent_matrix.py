#!/usr/bin/env python3
"""A value that keeps lists in an array of fixed size, in a bounded vector or
in an optional is lent with its lists, as one with a list in a field (#2430).

    array_of_lists_lent_matrix.py IRONC [--jobs N] [--part I/N] [--valgrind] [--print]

A call lent such a value is given its bytes and shares its lists. What the
callee sees of a change made where the value is kept was the change or the
state before it, depending on where the argument was read from and on what
the compiler knew of the callee: the lists were copied in depth for some
arguments. KINDS are the values, ORIGINS the places the argument is read
from, CHANGES what the callee does to that place before it reads the
parameter. Every cell must end as the same cell of the kind `list`, whose
list is a plain field: with the same answer, or with the program stopped.
One program is built for each kind, with the checker off; an environment
variable picks the cell. `--valgrind` runs each cell under it, and
`--part I/N` takes that share of the kinds, beside `list`.
"""
import os
import resource
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

ROW = '''object Row {
    var items: [Int]
    var k: Int
    init(a: Int, b: Int) {
        self.items = [a, b]
        self.k = a
    }
}
'''
BOX = '''object Inner {
    var a: [[Int]; 2]
    init() { self.a = [[1, 2], [1, 2]] }
}
'''
WRAP = '''object Wrap[T] {
    var a: [[T]; 2]
    init(x: T, y: T) { self.a = [[x, y], [x, y]] }
}
'''
# name: (declarations, type of the field, its first value, the place of a list in it)
KINDS = {
    'list': ('', '[[Int]]', '[[1, 2], [1, 2]]', '[0]'),
    'fixed': ('', '[[Int]; 2]', '[[1, 2], [1, 2]]', '[0]'),
    'bounded': ('', '[[Int]; <=4]', '[[1, 2], [1, 2]]', '[0]'),
    'rows': (ROW, '[Row; 2]', '[Row(1, 2), Row(1, 2)]', '[0].items'),
    'bounded_rows': (ROW, '[Row; <=4]', '[Row(1, 2), Row(1, 2)]', '[0].items'),
    'nested': ('', '[[[Int]; 2]; 2]', '[[[1, 2], [1, 2]], [[1, 2], [1, 2]]]', '[0][1]'),
    'fixed_of_bounded': ('', '[[[Int]; <=2]; 2]', '[[[1, 2], [1, 2]], [[1, 2], [1, 2]]]', '[0][1]'),
    'object': (BOX, 'Inner', 'Inner()', '.a[0]'),
    'generic': (WRAP, 'Wrap[Int]', 'Wrap[Int](1, 2)', '.a[0]'),
}
# A view of something an element of such a list owns, in a parameter, while
# the callee changes it: the call keeps the lists and not their elements, so
# the call is E0377 on every build, for each of these as for the first.
VIEWS = ('[[Name]]', '[[Name]; 2]', '[[Name]; <=3]')
VIEW = '''object Name {
    var s: String
    init() { self.s = "a name long enough to be on the heap {1}" }
}
object B {
    var ls: TYPE
    init() { self.ls = [[Name()], [Name()]] }
}
var g = B()
func change() { g.ls[0][0].s = "another name long enough to be on the heap {2}" }
func use(o: B) {
    val v = o.ls[0][0].s.bytes()
    change()
    println("{v[0]}")
}
func main() { use(g) }
'''
ORIGINS = {
    'global': ('', 'g', 'g'),
    'field': ('', 'gh.b', 'gh.b'),
    'element': ('', 'gs[0]', 'gs[0]'),
    'element_at': ('', 'gs[ix]', 'gs[0]'),
    'get': ('', 'gs.get(0)', 'gs[0]'),
    'fixed_element': ('', 'gf[0]', 'gf[0]'),
    'bounded_element': ('', 'gb[0]', 'gb[0]'),
    'behind_handle': ('', 'sh.b', 'sh.b'),
    'map': ('', 'gm.get(1)', None),
    'for': ('for e in gs', 'e', 'gs[0]'),
    'for_fixed': ('for e in gf', 'e', 'gf[0]'),
    'for_bounded': ('for e in gb', 'e', 'gb[0]'),
}
LOCALS = {
    'local': ('var b = B()', 'b'),
    'local_field': ('var h = H()', 'h.b'),
    'local_element': ('var xs = [B(), B()]', 'xs[0]'),
    'local_fixed': ('var xs: [B; 2] = [B(), B()]', 'xs[0]'),
    'local_handle': ('val h = shared H()', 'h.b'),
}
# What is done to the place P: `{p}` the value, `{l}` the place of a list in it.
CHANGES = {
    'nothing': 'ix = 0',
    'number': '{p}.n = 5',
    'inside': '{p}.ls{l}[0] = 777',
    'replace_list': '{p}.ls{l} = [7, 8, 9]',
    'grow': 'for k in range(64) {{ {p}.ls{l}.push(k) }}',
    'clear': '{p}.ls{l}.clear()',
    'assign_field': '{p}.ls = B().ls.copy()',
    'assign_whole': '{p} = B()',
}


def program(kind):
    decls, ty, first, at = KINDS[kind]
    out = ['import os\n', decls, f'''object B {{
    var ls: {ty}
    var n: Int
    init() {{
        self.ls = {first}
        self.n = 1
    }}
''']
    changes = {c: t for c, t in CHANGES.items() if c != 'assign_whole'}
    for c, t in changes.items():
        out.append(f'    func m_{c}(o: B) {{\n        {t.format(p="self", l=at)}\n        say(o)\n    }}\n')
    out.append(f'''}}
object H {{
    var b: B
    init() {{ self.b = B() }}
}}
var ix = 0
var g = B()
var gh = H()
var gs = [B(), B()]
var gf: [B; 2] = [B(), B()]
var gb: [B; <=4] = [B(), B()]
val sh = shared H()
var gm: Map[Int, B] = Map[Int, B]()
func say(o: B) {{ println("{{o.ls{at}[0]}} {{o.ls{at}.len()}} {{o.n}}") }}
''')
    cells, arms = [], []

    def arm(name, body):
        cells.append(name)
        arms.append(f'    if w == "{name}" {{\n{body}    }}\n')
    for o, (loop, arg, place) in ORIGINS.items():
        for c, t in CHANGES.items():
            if place is None and c != 'nothing':
                continue
            f = f'f_{o}_{c}'
            out.append(f'func {f}(o: B) {{\n    {t.format(p=place, l=at)}\n    say(o)\n}}\n')
            out.append(f'func h_{o}_{c}(o: B) {{ {f}(o) }}\n')
            for way, call in (('call', f'{f}({arg})'), ('handed_on', f'h_{o}_{c}({arg})'),
                              ('value', f'apply({arg}, {f})')):
                body = f'        {call}\n'
                if loop:
                    body = f'        {loop} {{\n            {call}\n            break\n        }}\n'
                arm(f'{o}.{c}.{way}', body)
    out.append('func apply(o: B, f: func(B) -> Void) { f(o) }\n'
               'func after(o: B, f: func() -> Void) {\n    f()\n    say(o)\n}\n')
    for o, (make, place) in LOCALS.items():
        for c, t in CHANGES.items():
            arm(f'{o}.{c}.lambda', f'        {make}\n        after({place}, func() {{ {t.format(p=place, l=at)} }})\n')
            if c in changes:
                arm(f'{o}.{c}.receiver', f'        {make}\n        {place}.m_{c}({place})\n')
    out.append('func main() {\n    gm.put(1, B())\n    val e0 = OS.env("CELL")\n'
               '    if e0 == null { return }\n    val w = e0\n' + ''.join(arms) + '}\n')
    return ''.join(out), cells


# The array itself as the argument, and a copy of a parameter that is
# returned: what the callee reads after a write inside a list (the change,
# wherever the array was read from), a list that grows or is replaced (the
# program stops), and a copy that is the caller's own (it shared the buffers
# of the parameter, and both were freed).
DIRECT = ('[[Int]; 2]', '[[Int]; <=4]')
PLACES = {'field': 'g.ls', 'element': 'gs[0].ls', 'get': 'gs.get(0).ls', 'inner': 'gh.b.ls', 'global': 'ga'}


def direct(ironc, work, i):
    out = [f"""import os
object B {{
    var ls: {DIRECT[i]}
    init() {{ self.ls = [[1, 2], [1, 2]] }}
}}
object H {{
    var b: B
    init() {{ self.b = B() }}
}}
var g = B()
var gh = H()
var gs = [B(), B()]
var ga: {DIRECT[i]} = [[1, 2], [1, 2]]
func again(o: {DIRECT[i]}) -> {DIRECT[i]} {{ return o.copy() }}
func whole(o: B) -> B {{ return o.copy() }}
"""]
    arms, want = [], {}
    for n, place in PLACES.items():
        at = place.replace('.get(0)', '[0]')
        for c, t, w in (('inside', f'{at}[0][0] = 777', '777 2'),
                        ('grow', f'for k in range(64) {{ {at}[0].push(k) }}', 'stopped'),
                        ('replace', f'{at}[0] = [7, 8, 9]', 'stopped')):
            out.append(f'func {n}_{c}(o: {DIRECT[i]}) {{\n    {t}\n    println("{{o[0][0]}} {{o[0].len()}}")\n}}\n')
            arms.append(f'    if w == "{n}_{c}" {{ {n}_{c}({place}) }}\n')
            want[f'{n}_{c}'] = w
        arms.append(f'    if w == "{n}_copy" {{\n        var r = again({place})\n        r[0][0] = 9\n'
                    f'        println("{{r[0][0]}} {{{at}[0][0]}}")\n    }}\n')
        want[f'{n}_copy'] = '9 1'
    arms.append('    if w == "object_copy" {\n        var r = whole(g)\n        r.ls[0][0] = 9\n'
                '        println("{r.ls[0][0]} {g.ls[0][0]}")\n    }\n')
    want['object_copy'] = '9 1'
    d = os.path.join(work, f'direct{i}')
    os.mkdir(d)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(''.join(out) + 'func main() {\n    val e0 = OS.env("CELL")\n    if e0 == null { return }\n'
                '    val w = e0\n' + ''.join(arms) + '}\n')
    r = subprocess.run([ironc, 'build', 'p.iron', '-o', 'p', '--borrow-check=off'], cwd=d,
                       capture_output=True, text=True)
    if r.returncode != 0:
        return [f'{DIRECT[i]} given itself does not build: {(r.stdout + r.stderr)[:2000]}']
    got = {c: run(work, f'direct{i}', c, '--valgrind' in sys.argv) for c in want}
    return [f'{DIRECT[i]} given itself, {c}: {got[c]!r} and not {want[c]!r}' for c in want if got[c] != want[c]]


def build(ironc, work, kind):
    d = os.path.join(work, kind)
    os.mkdir(d)
    text, cells = program(kind)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(text)
    r = subprocess.run([ironc, 'build', 'p.iron', '-o', 'p', '--borrow-check=off'], cwd=d,
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f'{kind}: does not build\n{(r.stdout + r.stderr)[:3000]}')
    return kind, cells


def view_refused(ironc, work, i):
    path = os.path.join(work, f'view{i}.iron')
    with open(path, 'w') as f:
        f.write(VIEW.replace('TYPE', VIEWS[i]))
    r = subprocess.run([ironc, 'check', path, '--borrow-check=off'], cwd=work, capture_output=True, text=True)
    return r.returncode != 0 and 'E0377' in r.stdout + r.stderr


def run(work, kind, cell, valgrind):
    cmd = [os.path.join(work, kind, 'p')]
    if valgrind:
        cmd = ['valgrind', '-q', '--leak-check=full', '--error-exitcode=99'] + cmd
    r = subprocess.run(cmd, env={**os.environ, 'CELL': cell}, capture_output=True, text=True)
    if r.returncode == 0:
        return r.stdout.strip()
    if 'iron: ' in r.stderr and 'Invalid ' not in r.stderr:
        return 'stopped'
    return f'FAILED ({r.returncode}): {r.stderr[:400]}'


def main(argv):
    ironc = os.path.abspath(argv[1])
    jobs = int(argv[argv.index('--jobs') + 1]) if '--jobs' in argv else 2
    part, parts = map(int, argv[argv.index('--part') + 1].split('/')) if '--part' in argv else (1, 1)
    kinds = ['list'] + [k for i, k in enumerate(list(KINDS)[1:]) if i % parts == part - 1]
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))     # a stop is an abort
    bad = 0
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(jobs) as pool:
        cells = dict(pool.map(lambda k: build(ironc, work, k), kinds))
        names = cells['list']
        jobs_of = [(k, c) for k in kinds for c in names]
        got = dict(zip(jobs_of, pool.map(lambda j: run(work, *j, '--valgrind' in argv), jobs_of)))
        for i, refused in enumerate(pool.map(lambda i: view_refused(ironc, work, i), range(len(VIEWS)))):
            if not refused:
                print(f'a view under {VIEWS[i]} is not E0377')
                bad += 1
        for wrong in pool.map(lambda i: direct(ironc, work, i), range(len(DIRECT))):
            bad += len(wrong)
            for line in wrong:
                print(line)
    for c in names:
        want = got['list', c]
        if want == '' or want.startswith('FAILED'):
            print(f'list {c}: {want or "printed nothing"}')
            bad += 1
        for k in kinds:
            if got[k, c] != want:
                print(f'{k} {c}: {got[k, c]!r}, and a list in a field: {want!r}')
                bad += 1
            elif '--print' in argv:
                print(f'{k} {c}: {want}')
    stops = sum(v == 'stopped' for v in got.values())
    print(f'{len(got)} cells, {stops} stopped, {bad} wrong')
    if not bad:
        print('array_of_lists_lent OK')
    return 1 if bad or not stops or stops == len(got) else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
