#!/usr/bin/env python3
"""A loop or a stage over an array in bytes the function has of its own (#2670).

The guard of a loop over an array whose elements have a `drop` block goes
by the address of the elements. Where the array is a part of the variable
of an enclosing loop, or of an interface value seen as one of its
implementors, the emitter may have it as a value: the loop did not compile
(`#error "loop guard without its array or its slot"`), and a stage, which is
that loop, neither.

One program for each place of the array, a `for` loop and each stage over
it, and a change that the first or the second round makes through a
function value where the owner keeps the array: nothing, another variable,
the element being read, the next one, or the one of the round that is over
(which the enclosing round, call or arm may still have in use: it stops).
Every program compiles and makes no memory error. Nothing and another
variable run to the end with the right values. The release of an element
that is being read or still to be read stops the program before the `drop`
block runs, or is put off: what each round prints is always the element as
it was when the loop began, and no `drop` block has run by then.

  own_copy_matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--stride N] [--verdicts]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var drops = 0
interface Two { readonly func size() -> Int }
object Ia impl Two {
    var t: String
    init(i: Int) { self.t = name(i) }
    readonly func size() -> Int { return self.t.len() }
}
object Ib impl Two {
    var t: String
    var v: [Int]
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    init(i: Int) {
        self.t = name(i)
        self.v = [i]
        self.a = i
        self.b = i
        self.c = i
        self.d = i
    }
    readonly func size() -> Int { return self.t.len() + self.v[0] }
}
func two(i: Int) -> Two? {
    if i % 2 == 0 { return Ia(i) }
    return Ib(i)
}
func read(g: Two?) -> Int {
    if g != null { return g.size() }
    return 0
}
object D {
    var s: String
@PART@    init(i: Int) {
        self.s = name(i)
@FILL@    }
    drop { drops += 1 }
}
interface Shape {
    readonly func id() -> Int
    func put(i: Int)
}
object Poly impl Shape {
    var xs: @ARRAY@
@WIDE@    init() {
        self.xs = @INIT@
@WIDEFILL@    }
    readonly func id() -> Int { return 1 }
    func put(i: Int) { self.xs[i] = D(7) }
}
object Dot impl Shape {
    val n: Int
    readonly func id() -> Int { return self.n }
    func put(i: Int) { }
}
object Row {
    var xs: @ARRAY@
    init() { self.xs = @INIT@ }
}
func nop() { }
var hook: func() -> Void = nop
var round = 0
var spare = "spare"
'''
PARTS = {
    'plain': ('', '', 'p.s.upper().len()'),
    'iface': ('    var g: Two?\n', '        self.g = two(i)\n', 'p.s.upper().len() * 1000 + read(p.g)'),
}
WIDE = ('    var a: Int\n    var b: Int\n    var c: Int\n    var d: Int\n    var e: Int\n',
        '        self.a = 1\n        self.b = 1\n        self.c = 1\n        self.d = 1\n        self.e = 1\n')
# place: globals, the statements of `main` before, what opens the block the
# loop stands in, the array there, and the array where its owner keeps it
SHAPE = 'var s: Shape = Poly()\nfunc put(i: Int) { s.put(i) }\n'
PLACES = {
    'row': ('var rows: [@ARRAY@] = [@INIT@]\nfunc put(i: Int) { rows[0][i] = D(7) }\n', 'for row in rows {', 'row'),
    'row_field': ('var rows: [Row] = [Row()]\nfunc put(i: Int) { rows[0].xs[i] = D(7) }\n',
                  'for row in rows {', 'row.xs'),
    'array_row': ('var rows: [Row; 1] = [Row()]\nfunc put(i: Int) { rows[0].xs[i] = D(7) }\n',
                  'for row in rows {', 'row.xs'),
}
CHANGES = {'none': None, 'other': (0, 'spare = name(5)'), 'this': (0, 'put(0)'), 'next': (0, 'put(1)'),
           'finished': (1, 'put(0)')}
LOOPS = {
    'for': ('for p in @A@ {\n@B@}\n', ''),
    'forEach': ('@A@.forEach(func(p: D) {\n@B@})\n', ''),
    'map': ('val r = @A@.map(func(p: D) -> Int {\n@B@    return round\n})\nprintln("{r.len()}")\n', ''),
    'reduce': ('val r = @A@.reduce(0, func(a: Int, p: D) -> Int {\n@B@    return a + 1\n})\nprintln("{r}")\n', ''),
}
# The places a parameter, an arm and a narrowing give, in a function of their own.
CALLED = {
    'param_match': ('func run(t: Shape) {\n    match t {\n        Poly(q) -> {\n@LOOP@        }\n'
                    '        Dot(z) -> { println("dot") }\n    }\n}\n', 'q.xs'),
    'global_match': ('func run(t: Shape) {\n    match s {\n        Poly(q) -> {\n@LOOP@        }\n'
                     '        Dot(z) -> { println("dot") }\n    }\n}\n', 'q.xs'),
    'param_is': ('func run(t: Shape) {\n    if t is Poly {\n@LOOP@    }\n}\n', 't.xs'),
}


def program(place, part, wide, array, loop, change):
    decls, fill, read = PARTS[part]
    bounded = array == 'bounded'
    form = '[D; <=3]' if bounded else '[D; 2]'
    text = (HEAD.replace('@PART@', decls).replace('@FILL@', fill).replace('@WIDE@', WIDE[0] if wide else '')
            .replace('@WIDEFILL@', WIDE[1] if wide else ''))
    step = ''
    if CHANGES[change]:
        at, stmt = CHANGES[change]
        text_change = f'func change() {{ if round == {at} {{ {stmt} }} }}\n'
        step = '    hook()\n'
    else:
        text_change = 'func change() { }\n'
    body = f'    println("{{{read}}} {{drops == before}}")\n{step}    println("{{{read}}} {{drops == before}}")\n    round += 1\n'
    lines = lambda arr: ('val before = drops\n' + LOOPS[loop][0]).replace('@A@', arr).replace('@B@', body)
    if place in CALLED:
        shape, arr = CALLED[place]
        globs = SHAPE
        text += globs + text_change + shape.replace('@LOOP@', lines(arr))
        text += 'func main() {\n    hook = change\n    run(s)\n    println("end")\n}\n'
    else:
        globs, opens, arr = PLACES[place]
        text += globs + text_change
        text += f'func main() {{\n    hook = change\n    {opens}\n{lines(arr)}    }}\n    println("end")\n}}\n'
    return text.replace('@ARRAY@', form).replace('@INIT@', '[D(1), D(2)]')


def cases():
    for place in list(PLACES) + list(CALLED):
        for part in PARTS:
            for wide in (False, True):
                if wide and place in ('row', 'row_field', 'array_row'):
                    continue
                for array in ('fixed', 'bounded'):
                    for loop in LOOPS:
                        for change in CHANGES:
                            yield (f'{place}-{part}-{"wide" if wide else "small"}-{array}-{loop}-{change}',
                                   program(place, part, wide, array, loop, change))


def run_one(ironc, work, name, text):
    src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(text)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], cwd=work, capture_output=True, text=True)
    if b.returncode != 0:
        return name, 'build', (b.stdout + b.stderr)[-1500:]
    r = subprocess.run(['valgrind', '-q', exe], cwd=work, capture_output=True, text=True)
    os.remove(exe)
    change = name.split('-')[-1]
    stopped = r.returncode in (134, -6)
    if any(line.startswith('==') for line in r.stderr.splitlines()):
        return name, 'memory', r.stdout + r.stderr[-2500:]
    if stopped and change in ('none', 'other'):
        return name, 'stopped-wrongly', r.stdout + r.stderr[-800:]
    if not stopped and r.returncode != 0:
        return name, 'failed', r.stdout + r.stderr[-800:]
    want = ['38', '38'] * 2 if '-plain-' in name else ['38039', '38039', '38038', '38038']
    rows = [line.split() for line in r.stdout.splitlines() if line.endswith(('true', 'false'))]
    if [row[0] for row in rows] != want[:len(rows)] or not stopped and len(rows) != 4:
        return name, 'wrong', r.stdout
    # The element a round that is over had may be replaced: its block runs.
    if change != 'finished' and any(row[1] != 'true' for row in rows):
        return name, 'drop-ran', r.stdout
    return name, 'stopped' if stopped else 'clean', ''


def main():
    args, jobs, only, stride, verdicts, pos = sys.argv[1:], 4, None, 1, False, []
    i = 0
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--verdicts':
            verdicts = True; i += 1
        else:
            pos.append(args[i]); i += 1
    if len(pos) != 2:
        print(__doc__)
        return 2
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('own_copy_matrix SKIPPED (no valgrind)')
        return 0
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    todo = [c for c in cases() if only is None or only in c[0]][::stride]
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: run_one(ironc, work, *c), todo))
    counts, bad = {}, 0
    for name, verdict, detail in results:
        counts[verdict] = counts.get(verdict, 0) + 1
        if verdicts:
            print(f'verdict {name} {verdict}')
        if verdict not in ('clean', 'stopped'):
            bad += 1
            print(f'FAIL {name}: {verdict}\n{detail}')
    summary = ', '.join(f'{v} {k}' for k, v in sorted(counts.items()))
    print(f'own_copy_matrix {"FAILED" if bad else "OK"} ({len(results)} programs: {summary})')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
