#!/usr/bin/env python3
"""A list in use by a `for` loop or a stage cannot lose its buffer (#1842).

`for x in xs`, `xs.forEach(f)`, `xs.map(f)`, `xs.filter(f)` and
`xs.reduce(init, f)` read the elements of `xs` where they are. Without the
borrow checker the only protection is the pin of the list: while the loop
or the stage runs, a change that frees or moves the buffer, or takes
elements out of it, stops the program with the panic of a list in use
(manual 4.6, 6.9.7). Before #2011 a stage did not pin its list at all, so
a callback that pushed to it made the stage read the freed buffer, and
`clear()` of a list of strings did not look at the pin.

This writes one program for every combination that makes sense of

  stage   for, forEach, map, filter, reduce; `first`, a chain whose first
          stage runs the change (map, filter, reduce); `feed`, a chain
          whose first stage runs the change and feeds a forEach; and
          `later`, a chain whose second stage runs the change
  kind    the element type: Int, String, [String], an object with a
          String, an interface value (one implementor owns a list)
  place   where the list is and how the change reaches it: a local the
          lambda shares, a parameter, a global, a global changed by a
          function, a local lent to a function as `var`, a field changed
          by a method, a `shared` list, a second handle to a `shared` list
  change  in the first round only: 64 pushes, clear, remove, pop, insert,
          take, an assignment of a new list; or nothing

builds each without the checker, runs it, and requires exactly

  stopped        the panic of a list in use: every change under every
                 stage but `later`
  rejected       E0346: a `for` loop whose body changes the list by name
  clean          ends normally with the right sum and no valgrind error:
                 no change at all, and every change under `later`, whose
                 first stage is done with the list before the second runs
                 (so the pin does not outlast the stage)

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--release] [--expect-open] [--verdicts]

--stride N takes every Nth program (the test suite runs one in nineteen; run
the whole matrix by hand when the pin of a list or the lowering of a stage
or of a `for` loop is changed). --release builds with --release.

--expect-open is for a compiler from before #2011: a program that goes on,
with or without a memory error, where it must stop is counted and is no
failure. --verdicts prints the verdict of every program, to compare two
compilers.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'

HEAD = '''interface Shape {
    readonly func area() -> Int
}

object Sq impl Shape {
    val side: Int
    val name: String

    readonly func area() -> Int {
        return self.side + self.name.len()
    }
}

object Ci impl Shape {
    val r: Int
    val names: [String]

    readonly func area() -> Int {
        return self.r + self.names[0].len()
    }
}

object Order {
    val id: Int
    val name: String
}

var done: Bool = false
var total: Int = 0
var salt: Int = 7

func tag() -> String {
    return "{salt}"
}
'''

N = 8

# kind: element type, the element number i, a new element, what a round
# adds to the total, and the sum of that over the list as it was built.
KINDS = {
    'int': ('Int', lambda i: f'{i}', '99', 'x', 36),
    'string': ('String', lambda i: f'"s{i}" + tag()', '"zz" + tag()', 'x.len()', 24),
    'list': ('[String]', lambda i: f'["a{i}" + tag(), "b"]', '["q" + tag()]',
             '(x.len() + x[0].len())', 40),
    'object': ('Order', lambda i: f'Order({i}, "n{i}" + tag())', 'Order(9, "zz" + tag())',
               '(x.id + x.name.len())', 60),
    'interface': ('Shape',
                  lambda i: f'Sq({i}, "n{i}" + tag())' if i % 2 else f'Ci({i}, ["c{i}" + tag()])',
                  'Sq(9, "zz" + tag())', 'x.area()', 60),
}

CHANGES = {
    'push': 'var k = 0\n        while k < 64 {\n            @L@.push(@NEW@)\n            k += 1\n        }',
    'clear': '@L@.clear()',
    'remove': '@L@.remove(0)',
    'pop': 'val _ = @L@.pop()',
    'insert': '@L@.insert(0, @NEW@)',
    'take': 'val t = @L@.take()\n        total += t.len() - t.len()',
    'assign': '@L@ = [@NEW@]',
    'none': '',
}

ADD = 'func(a: Int, v: Int) -> Int { return a + v }'
STAGES = {
    'for': 'for x in @L@ {\n        @B@\n        total += @USE@\n    }',
    'forEach': '@L@.forEach(func(x: @T@) {\n        @B@\n        total += @USE@\n    })',
    'map': 'val r = @L@.map(func(x: @T@) -> Int {\n        @B@\n        return @USE@\n    })\n'
           '    total += r.reduce(0, ' + ADD + ')',
    'filter': 'val r = @L@.filter(func(x: @T@) -> Bool {\n        @B@\n        total += @USE@\n'
              '        return true\n    })\n    total += r.len() - ' + str(N),
    'reduce': 'total += @L@.reduce(0, func(acc: Int, x: @T@) -> Int {\n        @B@\n'
              '        return acc + @USE@\n    })',
    'first': 'total += @L@.map(func(x: @T@) -> Int {\n        @B@\n        return @USE@\n    })'
             '.filter(func(v: Int) -> Bool { return v >= 0 }).reduce(0, ' + ADD + ')',
    'feed': '@L@.filter(func(x: @T@) -> Bool {\n        @B@\n        return @USE@ >= 0\n    })'
            '.forEach(func(x: @T@) { total += @USE@ })',
    'later': 'total += @L@.filter(func(x: @T@) -> Bool { return @USE@ >= 0 })'
             '.map(func(x: @T@) -> Int {\n        @B@\n        return @USE@\n    })'
             '.reduce(0, ' + ADD + ')',
}

PLACES = ['local', 'param', 'global', 'global_function', 'lent', 'field', 'shared', 'handle']


def program(stage, kind, place, change):
    typ, lit, new, use, _ = KINDS[kind]
    if change == 'assign' and place in ('shared', 'handle'):
        return None  # a `shared` list is changed through its handle, not replaced
    lits = '[' + ', '.join(lit(i) for i in range(1, N + 1)) + ']'

    def chg(lst):
        return CHANGES[change].replace('@L@', lst).replace('@NEW@', new)

    def body(what):
        if change == 'none':
            return 'salt = 7'
        return 'if not done {\n        done = true\n        ' + what + '\n        }'

    def stage_of(lst, what):
        return (STAGES[stage].replace('@B@', body(what)).replace('@L@', lst)
                .replace('@T@', typ).replace('@USE@', use))

    out = [HEAD]
    end = '    println("done {total}")\n}\n'
    if place == 'local':
        out.append(f'\nfunc main() {{\n    var xs: [{typ}] = {lits}\n    {stage_of("xs", chg("xs"))}\n{end}')
    elif place == 'param':
        out.append(f'\nfunc run(var xs: [{typ}]) {{\n    {stage_of("xs", chg("xs"))}\n}}\n'
                   f'\nfunc main() {{\n    var xs: [{typ}] = {lits}\n    run(xs)\n{end}')
    elif place == 'global':
        out.append(f'var G: [{typ}] = []\n'
                   f'\nfunc main() {{\n    G = {lits}\n    {stage_of("G", chg("G"))}\n{end}')
    elif place == 'global_function':
        out.append(f'var G: [{typ}] = []\n\nfunc change() {{\n        {chg("G")}\n}}\n'
                   f'\nfunc main() {{\n    G = {lits}\n    {stage_of("G", "change()")}\n{end}')
    elif place == 'lent':
        out.append(f'\nfunc change(var ys: [{typ}]) {{\n        {chg("ys")}\n}}\n'
                   f'\nfunc main() {{\n    var xs: [{typ}] = {lits}\n    {stage_of("xs", "change(xs)")}\n{end}')
    elif place == 'field':
        out.append(f'\nobject Store {{\n    var rows: [{typ}]\n\n    init() {{\n        self.rows = {lits}\n    }}\n'
                   f'\n    func change() {{\n        {chg("self.rows")}\n    }}\n'
                   f'\n    func run() {{\n    {stage_of("self.rows", "self.change()")}\n    }}\n}}\n'
                   f'\nfunc main() {{\n    var s = Store()\n    s.run()\n{end}')
    else:
        lst = 'ys' if place == 'handle' else 'xs'
        second = '    val ys = xs\n' if place == 'handle' else ''
        out.append(f'\nfunc main() {{\n    var xs: shared [{typ}] = shared {lits}\n{second}'
                   f'    {stage_of("xs", chg(lst))}\n{end}')
    return ''.join(out)


def expected(stage, kind, place, change):
    if change == 'none' or stage == 'later':
        return 'clean'
    if stage == 'for' and place in ('local', 'param', 'global'):
        return 'rejected'
    return 'stopped'


def cases():
    for stage in STAGES:
        for kind in KINDS:
            for place in PLACES:
                for change in CHANGES:
                    text = program(stage, kind, place, change)
                    if text is not None:
                        yield (f'{stage}-{kind}-{place}-{change}', text,
                               expected(stage, kind, place, change), KINDS[kind][4])


def run_one(ironc, work, flags, name, text, total):
    src = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(text)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe] + flags, cwd=work,
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'build-timeout', ''
    if b.returncode != 0:
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', b.stdout + b.stderr)))
        if codes == ['E0346']:
            return name, 'rejected', ''
        return name, 'build', (b.stdout + b.stderr)[-2000:]
    try:
        r = subprocess.run([exe], cwd=work, capture_output=True, text=True, timeout=120)
        if r.returncode in (134, -6) and PIN in r.stderr:
            return name, 'stopped', ''
        if r.returncode != 0:
            return name, 'failed', f'exit {r.returncode}\n{r.stdout[-500:]}{r.stderr[-1500:]}'
        v = subprocess.run(['valgrind', '-q', '--error-exitcode=77', exe], cwd=work,
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'run-timeout', ''
    finally:
        try:
            os.remove(exe)
        except OSError:
            pass
    if v.returncode != 0 or any(line.startswith('==') for line in v.stderr.splitlines()):
        return name, 'memory', v.stderr[-3000:]
    last = r.stdout.strip().splitlines()[-1:] or ['']
    if last[0] != f'done {total}':
        return name, 'wrong', r.stdout[-500:]
    return name, 'clean', ''


def main():
    args = sys.argv[1:]
    jobs, only, expect_open, listing, stride = 4, None, False, False, 1
    verdicts = False
    flags = []
    pos = []
    i = 0
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--release':
            flags.append('--release'); i += 1
        elif args[i] == '--expect-open':
            expect_open = True; i += 1
        elif args[i] == '--list':
            listing = True; i += 1
        elif args[i] == '--verdicts':
            verdicts = True; i += 1
        else:
            pos.append(args[i]); i += 1
    todo = [c for c in cases() if only is None or only in c[0]][::stride]
    if listing:
        for c in todo:
            print(c[0], c[2])
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('list_in_use_matrix SKIPPED (no valgrind)')
        return 0
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        results = list(pool.map(lambda c: run_one(ironc, work, flags, c[0], c[1], c[3]), todo))
    counts = {}
    bad = 0
    opened = 0
    for (name, _, want, _), (_, verdict, detail) in zip(todo, results):
        counts[verdict] = counts.get(verdict, 0) + 1
        if verdicts:
            print(f'verdict {name} {verdict}')
        if verdict == want:
            continue
        if expect_open and want == 'stopped' and verdict in ('memory', 'wrong', 'clean'):
            opened += 1
            print(f'open {name}: {verdict}')
            continue
        bad += 1
        print(f'FAIL {name}: {verdict}, expected {want}\n{detail}')
    summary = ', '.join(f'{v} {k}' for k, v in sorted(counts.items()))
    if bad:
        print(f'list_in_use_matrix FAILED ({len(results)} programs: {summary})')
        return 1
    if expect_open:
        print(f'list_in_use_matrix: {opened} programs go on where they must stop')
    print(f'list_in_use_matrix OK ({len(results)} programs: {summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
