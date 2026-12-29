#!/usr/bin/env python3
"""The variable of a `for` loop never reads a stale length of a map or a set
its element is or owns (#3007).

The variable has the bytes of the element: for a table, the length and the
pointers to the arrays it shares with the element. A `put`, `add`, `remove`
or `clear` of the element's table made while the round may still read the
variable moves no array, so a pin of the arrays let it go on, and the
variable read the length it had beside the entries as they are now: `2000`
for a set of two that was cleared (two items by its length, none to visit).
The round pins the table as a call that is lent one does
(lent_table_changed/matrix.py, #2862), and the change stops the program.

This writes one program for every combination of

  table   a set, a map
  shape   what is looped over and where the element has the table: a list
          of tables (table), a list of objects with the table in a field
          (field), in a field of an object in a field (nested), a
          `layout: soa` list (soa), a view of a list (view), an array of
          fixed size (fixed), a bounded vector (bounded)
  route   who makes the change: a function called by name (callee), a
          function value (fnvalue)
  change  an entry added (new), added again (same), added until the table
          grows (grow), removed (remove), an absent one removed (absent),
          the table cleared (clear), taken (take), assigned (assign); and
          has, len, copy, which only read
  when    before the variable is read (before), between two reads
          (between), after the last read (after); and before the read, the
          table of the element of the next round (next) or of the round
          before (prev)

Each round prints what the variable reads: the length, a thousand times,
plus the number of entries a walk visits. After the loop the tables are
read where they are. Each program

  - is accepted by `check` without the checker;
  - stops with the panic of the pin where the change is made while the
    variable may still read the table (before, between), whether or not
    the entry was there, having printed what the rounds read until then;
  - runs to its end otherwise and prints what the model says. The keep of
    a round over a list or a view ends after the last read of the
    variable (after). A loop over an array of fixed size or a bounded
    vector reads its own copy of the array, and pins every table a round
    has still to end for: it stops for `after` and `next` as well, and
    not for `prev`.

  table_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                  [--stride N] [--valgrind] [--expect-stale]

--valgrind runs the programs that end normally under valgrind.
--expect-stale is for a compiler from before the change: a program that
does not do what it must is counted and is no failure.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'iron: list changed while a pointer to one of its elements is in use'
TABLES = ('set', 'map')
SHAPES = ('table', 'field', 'nested', 'soa', 'view', 'fixed', 'bounded')
ARRAYS = ('fixed', 'bounded')
ROUTES = ('callee', 'fnvalue')
# change -> the entries a table of two holds afterwards
CHANGES = {'new': 3, 'same': 2, 'grow': 42, 'remove': 1, 'absent': 2, 'clear': 0, 'take': 0, 'assign': 0}
READS = ('has', 'len', 'copy')
WHEN = ('before', 'between', 'after', 'next', 'prev')
N = 3


def statement(table, t, change):
    s = table == 'set'

    def ins(i):
        return f'{t}.add(name({i}))' if s else f'{t}.put(name({i}), {i})'
    return {
        'new': ins(3),
        'same': ins(1),
        'grow': f'for k in range(40) {{ {ins("k + 10")} }}',
        'remove': f'{t}.remove(name(1))',
        'absent': f'{t}.remove(name(9))',
        'clear': f'{t}.clear()',
        'take': f'val gone = {t}.take()\n        sink(gone.len())',
        'assign': f'{t} = {"Set[String]" if s else "Map[String, Int]"}()',
        'has': f'if {t}.has(name(1)) {{ sink(1) }}',
        'len': f'sink({t}.len())',
        'copy': f'val c = {t}.copy()\n        sink(c.len())',
    }[change]


def program(table, shape, route, change, when):
    s = table == 'set'
    ty = 'Set[String]' if s else 'Map[String, Int]'
    fill = ('t.add(name(1))\n    t.add(name(2))' if s else 't.put(name(1), 1)\n    t.put(name(2), 2)')
    elem, reach, mk = {'table': (ty, '', 'mk()'), 'nested': ('O', '.w.t', 'O()')}.get(shape, ('W', '.t', 'W()'))
    decl = {'soa': f'[{elem}, layout: soa]', 'fixed': f'[{elem}; {N}]',
            'bounded': f'[{elem}; <= {N + 1}]'}.get(shape, f'[{elem}]')
    call = 'hook(i)' if route == 'fnvalue' else 'change(i)'
    read = f'        println("{{tally(w{reach})}}")\n'
    body = {'between': read + f'        {call}\n' + read, 'after': read + f'        {call}\n'}.get(
        when, f'        {call}\n' + read)
    t = {'next': 'i + 1', 'prev': 'i - 1'}.get(when, 'i')
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
func sink(n: Int) {{}}
func mk() -> {ty} {{
    var t = {ty}()
    {fill}
    return t
}}
func tally(t: {ty}) -> Int {{
    var n = 0
    for x in t.{'values' if s else 'keys'}() {{ n += 1 }}
    return t.len() * 1000 + n
}}
object W {{
    var t: {ty}
    var n: Int
    init() {{
        self.t = mk()
        self.n = 0
    }}
}}
object O {{
    var w: W
    init() {{ self.w = W() }}
}}
var ws: {decl} = [{', '.join([mk] * N)}]
func change(i: Int) {{
    val at = {t}
    if at >= 0 and at < {N} {{
        {statement(table, f'ws[at]{reach}', change)}
    }}
}}
var hook: func(Int) -> Void = change
func main() {{
    var i = 0
    for w in {'ws.view()' if shape == 'view' else 'ws'} {{
{body}        i += 1
    }}
    println("end")
    for k in range({N}) {{ println("{{tally(ws[k]{reach})}}") }}
}}
'''


def expected(shape, change, when):
    """(lines printed, stopped)"""
    changes = change in CHANGES
    held = {'before', 'between'} | ({'after', 'next'} if shape in ARRAYS else set())
    now = [2] * N
    lines = []
    for r in range(N):
        t = {'next': r + 1, 'prev': r - 1}.get(when, r)
        if when in ('between', 'after'):
            lines.append(now[r])
        if changes and 0 <= t < N:
            if when in held:
                return [str(n * 1001) for n in lines], True
            now[t] = CHANGES[change]
        if when != 'after':
            lines.append(now[r])
    return [str(n * 1001) for n in lines] + ['end'] + [str(n * 1001) for n in now], False


def cases():
    for shape in SHAPES:
        for when in WHEN:
            for route in ROUTES:
                for change in tuple(CHANGES) + READS:
                    for table in TABLES:
                        yield table, shape, route, change, when


# On Windows ironc gives a program the suffix .exe, and abort() ends it with
# one of two statuses.
WINDOWS = os.name == 'nt'
EXE = '.exe' if WINDOWS else '.bin'
ABORTS = (3, 0xC0000409) if WINDOWS else (134, -6)


def run_one(ironc, work, case, valgrind):
    tag = '_'.join(case)
    src, exe = os.path.join(work, tag + '.iron'), os.path.join(work, tag + EXE)
    with open(src, 'w') as f:
        f.write(program(*case))
    p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600)
    if p.returncode != 0:
        return tag, 'fail', f'does not build:\n{(p.stdout + p.stderr)[:900]}'
    want, stops = expected(case[1], case[3], case[4])
    cmd = ['valgrind', '-q', '--error-exitcode=77'] if valgrind and not stops else []
    p = subprocess.run(cmd + [exe], capture_output=True, text=True, timeout=300)
    os.remove(exe)
    got = p.stdout.splitlines()
    if got != want:
        return tag, 'fail', f'printed {got}, expected {want} (exit {p.returncode}) {p.stderr[:300]}'
    if stops:
        if p.returncode not in ABORTS or PIN not in p.stderr:
            return tag, 'fail', f'expected the pin to stop it (exit {p.returncode}): {p.stderr[:300]}'
        return tag, 'stop', ''
    if p.returncode != 0:
        return tag, 'fail', f'exit {p.returncode}: {p.stderr[:900]}'
    return tag, 'ok', ''


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs, stride, only, listing, valgrind, stale = 4, 1, None, False, False, False
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--list':
            listing = True; i += 1
        elif args[i] == '--valgrind':
            valgrind = True; i += 1
        elif args[i] == '--expect-stale':
            stale = True; i += 1
        else:
            print(f'unknown argument {args[i]}')
            return 2
    todo = [c for c in cases() if not only or only in '_'.join(c)][::stride]
    if listing:
        for c in todo:
            print('_'.join(c), 'stop' if expected(c[1], c[3], c[4])[1] else 'run')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'fail': 0}
    shown = 0
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, valgrind), todo):
            counts[status] += 1
            if status == 'fail' and not stale and shown < 12:
                shown += 1
                print(f'FAIL {tag}: {detail}')
    summary = f'{len(todo)} programs: {counts["ok"]} ran to the end, {counts["stop"]} stopped at the pin'
    if stale:
        print(f'for_round_table_matrix with an older compiler: {summary}, {counts["fail"]} did neither as they must')
        return 0
    if counts['fail']:
        print(f'for_round_table_matrix FAILED: {counts["fail"]} of {summary}')
        return 1
    print(f'for_round_table_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
