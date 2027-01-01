#!/usr/bin/env python3
"""A part with a `drop` block replaced while the value that holds it is lent
to a call (#2581): the checker refuses what the run stops, and nothing else.

An object of numbers with a `drop` block owns no memory. Replacing one in a
value a call was lent ends the part while the call may still read it, and the
program stops there (iron_lent_guard_object, #2390). The rule for operands in
use (borrow_operands.c) reports it, E0377, as it does for a String.

One program for each combination that makes sense of

  value   what is lent: an object that holds the part, the part itself, one
          two levels down, an optional one, a tuple, an array of fixed size of
          them, one beside a String, one beside a list, a `nocopy` part, one
          that also has a `copy` block; `number`, without any `drop` block;
          one with a list of parts, a list of parts itself, and one with a
          list of numbers
  place   where it lies: a local, a global, a field, behind a `shared` handle,
          an element of a list, of an array, of a bounded vector
  change  what is done there: the part replaced, the whole value replaced, a
          method that replaces the part, a number beside it, another value of
          the type, the part of another element, the list added to, emptied
  route   who does it: a lambda the callee runs, one that is named by a second
          `val` (`second`), a named function it is given, by way of a `val` too
          (`val`, `valcall` as a later operand),
          the callee itself, a later operand, a callee that lends the value
          to another while it runs a function (`relay`), a method called
          through an interface, and before or after the call (`before`,
          `after`)

The cells of one value and place are functions of one program, which is
checked, and built with the checker off and run once for each of them. The
oracle is the run: a program that stops, or reads a part after its `drop`
block ran, is E0377 in `on` and in `strict`, and one that runs to its end is
accepted in both. known() names the cells that differ, each with its reason; one that no
longer does fails as well.

  operand_ended_part_matrix.py IRONC WORKDIR [-j N] [--part K/N] [--only SUBSTRING] [-v]
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

DECLS = '''var ended: Int = 0
object Res {
    var n: Int
    init(i: Int) { self.n = i }
    drop { if self.n == 1 { ended = 1 } }
}
nocopy object Tok {
    var n: Int
    init(i: Int) { self.n = i }
    drop { if self.n == 1 { ended = 1 } }
}
object Cop {
    var n: Int
    init(i: Int) { self.n = i }
    copy { self.n = self.n }
    drop { if self.n == 1 { ended = 1 } }
}
object Num {
    var n: Int
    init(i: Int) { self.n = i }
}
'''

LONG = '"a name too long to be kept inline, number {i}"'


def holder(part, extra='', init=''):
    return f'''object V {{
    var r: {part}
    var k: Int
{extra}    init(i: Int) {{
        self.r = {part}(i)
        self.k = i
{init}    }}
    func renew(i: Int) {{ self.r = {part}(i) }}
}}
'''


# name: (declarations, type, making one, reading it, replacing the part,
#        a number beside it, a method that replaces the part)
VALUES = {
    'holder': (holder('Res'), 'V', 'V({i})', '{x}.r.n', '{x}.r = Res(9)', '{x}.k = 9', '{x}.renew(9)'),
    'part': ('', 'Res', 'Res({i})', '{x}.n', '{x} = Res(9)', '{x}.n = {x}.n', None),
    'deep': (holder('Res') + '''object W {
    var v: V
    var k: Int
    init(i: Int) {
        self.v = V(i)
        self.k = i
    }
}
''', 'W', 'W({i})', '{x}.v.r.n', '{x}.v.r = Res(9)', '{x}.v.k = 9', '{x}.v.renew(9)'),
    'optional': ('''object O {
    var r: Res?
    var k: Int
    init(i: Int) {
        self.r = Res(i)
        self.k = i
    }
    func renew(i: Int) { self.r = null }
    readonly func read() -> Int {
        if self.r != null { return self.r.n }
        return -1
    }
}
''', 'O', 'O({i})', '{x}.read()', '{x}.r = null', '{x}.k = 9', '{x}.renew(9)'),
    'tuple': ('''func first(t: (Res, Int)) -> Int {
    val (r, k) = t
    return r.n
}
''', '(Res, Int)', '(Res({i}), {i})', 'first({x})', None, None, None),
    'array': ('''object A {
    var rs: [Res; 2]
    var k: Int
    init(i: Int) {
        self.rs = [Res(i), Res(i + 20)]
        self.k = i
    }
    func renew(i: Int) { self.rs[0] = Res(i) }
}
''', 'A', 'A({i})', '{x}.rs[0].n', '{x}.rs[0] = Res(9)', '{x}.k = 9', '{x}.renew(9)'),
    'string': (holder('Res', '    var s: String\n', f'        self.s = {LONG}\n'),
               'V', 'V({i})', '{x}.r.n + {x}.s.len() * 0', '{x}.r = Res(9)', '{x}.k = 9', '{x}.renew(9)'),
    'list': (holder('Res', '    var xs: [Int]\n', '        self.xs = [i, i]\n'),
             'V', 'V({i})', '{x}.r.n + {x}.xs.len() * 0', '{x}.r = Res(9)', '{x}.k = 9', '{x}.renew(9)'),
    'nocopy': (holder('Tok'), 'V', 'V({i})', '{x}.r.n', '{x}.r = Tok(9)', '{x}.k = 9', '{x}.renew(9)'),
    'copied': (holder('Cop'), 'V', 'V({i})', '{x}.r.n', '{x}.r = Cop(9)', '{x}.k = 9', '{x}.renew(9)'),
    'number': (holder('Num'), 'V', 'V({i})', '{x}.r.n', '{x}.r = Num(9)', '{x}.k = 9', '{x}.renew(9)'),
    # The list itself, whose element is read through the buffer it has now.
    'listed': ('', '[Res]', '[Res({i} + 20)]', '{x}.len()', '{x}[0] = Res(9)', None, None),
    'ints': ('''object I {
    var xs: [Int]
    var k: Int
    init(i: Int) {
        self.xs = [i, i]
        self.k = i
    }
}
''', 'I', 'I({i})', '{x}.k', None, '{x}.xs[0] = 9', None),
    # A list of parts in the value.
    'parts': ('''object L {
    var rs: [Res]
    var k: Int
    init(i: Int) {
        self.rs = [Res(i + 20)]
        self.k = i
    }
}
''', 'L', 'L({i})', '{x}.k', '{x}.rs[0] = Res(9)', '{x}.k = 9', None),
}

# Does another element hold a part that is ended?
PARTED = {v: d[4] is not None and v not in ('number', 'listed') for v, d in VALUES.items()}

# name: (declarations, statements, the place, another value of the type, the
#        part of it that is a list)
PLACES = {
    'local': ('', 'var h = {one}\nvar other = {two}', 'h', 'other', None),
    'global': ('var h: {T} = {one}\nvar other: {T} = {two}\n', '', 'h', 'other', None),
    'field': ('object Box2 {{\n    var a: {T}\n    var b: {T}\n    init() {{\n        self.a = {one}\n'
              '        self.b = {two}\n    }}\n}}\n', 'var bx = Box2()', 'bx.a', 'bx.b', None),
    'shared': ('object Cell {{\n    var a: {T}\n    var b: {T}\n    init() {{\n        self.a = {one}\n'
               '        self.b = {two}\n    }}\n}}\n', 'val c = shared Cell()', 'c.a', 'c.b', None),
    'element': ('', 'var hs: [{T}] = []\nhs.push({one})\nhs.push({two})', 'hs[0]', 'hs[1]', 'hs'),
    'gelement': ('var hs: [{T}] = []\n', 'hs.push({one})\nhs.push({two})', 'hs[0]', 'hs[1]', 'hs'),
    'slot': ('', 'var hs: [{T}; 2] = [{one}, {two}]', 'hs[0]', 'hs[1]', None),
    'bounded': ('', 'var hs: [{T}; <= 4] = []\nhs.push({one})\nhs.push({two})', 'hs[0]', 'hs[1]', 'hs'),
}

CHANGES = ('part', 'whole', 'method', 'number', 'other', 'grow', 'clear')
ROUTES = ('lambda', 'second', 'named', 'val', 'callee', 'later', 'valcall', 'relay', 'iface', 'before', 'after')
NAMED = ('named', 'val', 'callee', 'later', 'valcall', 'relay')   # by a function that has a name
GLOBAL = ('global', 'gelement')


def change_text(value, place, change):
    _, _, make, _, part, number, method = VALUES[value]
    _, _, x, y, items = PLACES[place]
    if (change in ('part', 'other') and not part) or (change == 'number' and not number):
        return None
    if change == 'part':
        return part.format(x=x)
    if change == 'whole':
        return f'{x} = {make.format(i=9)}'
    if change == 'method':
        return method.format(x=x) if method else None
    if change == 'number':
        return number.format(x=x)
    if change == 'other':
        return part.format(x=y)
    if not items:
        return None
    return f'{items}.push({make.format(i=8)})' if change == 'grow' else f'{items}.clear()'


def cell(value, place, change, route, n):
    """The declarations and the function `c{n}` of one cell, or None."""
    _, t, make, read, *_ = VALUES[value]
    _, pstmt, x, _, _ = PLACES[place]
    does = change_text(value, place, change)
    if does is None or (change == 'clear' and route == 'before'):
        return None
    # A function that has a name reaches a global alone.
    if route in NAMED and place not in GLOBAL:
        return None
    # A list and an array have no tuples for elements (E0202).
    if value == 'tuple' and place in ('element', 'gelement', 'slot', 'bounded'):
        return None
    # A lambda given to a method of an interface may be kept, and one that a second
    # name holds too: E0328 for a list.
    if route in ('iface', 'second') and (place in ('element', 'gelement') or value in ('list', 'listed', 'parts', 'ints')):
        return None
    body = pstmt.format(T=t, one=make.format(i=1), two=make.format(i=2)).split('\n') if pstmt else []
    lam = f'func() {{ {does} }}'
    decls = f'func alter{n}() {{ {does} }}\n' if route in NAMED else ''
    got = read.format(x='v')
    call = {'lambda': f'use({x}, {lam})', 'named': f'use({x}, alter{n})', 'callee': f'own{n}({x})',
            'second': f'use({x}, g)', 'val': f'use({x}, f)', 'valcall': f'show({x}, f())',
            'later': f'show({x}, next{n}())', 'relay': f'relay({x}, alter{n})',
            'iface': f'r.rd({x}, {lam})', 'before': f'use({x}, func() {{ }})',
            'after': f'show({x}, 0)'}[route]
    if route == 'callee':
        decls += f'func own{n}(v: {t}) -> Int {{\n    alter{n}()\n    return {got}\n}}\n'
    elif route in ('later', 'valcall'):
        decls += f'func next{n}() -> Int {{\n    alter{n}()\n    return 0\n}}\n'
    if route == 'second':
        body += [f'val f = {lam}', 'val g = f']
    elif route in ('val', 'valcall'):
        body.append(f'val f = ' + (f'alter{n}' if route == 'val' else f'next{n}'))
    elif route == 'iface':
        body.append('val r: Reader = R1()')
    elif route == 'before':
        body += [does, 'ended = 0']
    body += [f'val got = {call}', 'val late = ended']
    if route == 'after':
        body.append(does)
    body.append('println("end {got} ended {late}")')
    return decls + f'func c{n}() {{\n    ' + '\n    '.join(body) + '\n}\n'


def unit(value, place, cells):
    """The program of `cells`, [(name, text)], and the lines of each."""
    decls, t, make, read, *_ = VALUES[value]
    got = read.format(x='v')
    fill = {'T': t, 'one': make.format(i=1), 'two': make.format(i=2)}
    text = DECLS + decls + PLACES[place][0].format(**fill) + f'''func use(v: {t}, f: func() -> Void) -> Int {{
    f()
    return {got}
}}
func show(v: {t}, z: Int) -> Int {{ return {got} }}
func relay(var v: {t}, f: func() -> Void) -> Int {{ return use(v, f) }}
interface Reader {{ readonly func rd(v: {t}, f: func() -> Void) -> Int }}
object R1 impl Reader {{
    var z: Int
    init() {{ self.z = 0 }}
    readonly func rd(v: {t}, f: func() -> Void) -> Int {{ return use(v, f) }}
}}
'''
    where = []
    for _, n, one in cells:
        first = text.count('\n') + 1
        text += one
        where.append((n, first, text.count('\n')))
    text += 'func main(args: [String]) {\n    val which = args[args.len() - 1]\n'
    for _, n, _ in cells:
        text += f'    if which == "{n}" {{ c{n}() }}\n'
    return text + '}\n', where


PRECISE = (('local', 'other'), ('shared', 'number'), ('shared', 'other'))


def known(value, place, change, route):
    """Why this cell may differ from the oracle, or None."""
    owns = value in ('string', 'list', 'listed', 'ints', 'parts')
    if change == 'other' and place == 'gelement' and route in NAMED \
            and PARTED[value]:
        return 'a change made by a function that has a name does not say which element, as for a String'
    if change == 'grow' and route not in ('before', 'after'):
        if route == 'relay':
            return 'an element given to a `var` parameter while its list grows, refused before'
        if owns or (value == 'nocopy' and place != 'bounded' and route not in ('later', 'valcall')):
            return 'a list that grows under an element that owns memory, or is `nocopy`, refused before'
    # A local that the lambda of a `val` captures, or a handle.
    if value == 'string' and route == 'second' and (place, change) in PRECISE:
        return None
    if owns and route in ('second', 'val', 'valcall') and change in ('part', 'number', 'other'):
        if value == 'listed' or change != 'part':
            return None if value == 'ints' else \
                'a function a `val` holds may change any value that owns memory, refused before'
    if value == 'ints' and change == 'number' and route not in ('before', 'after'):
        return 'a number written into a list of the value is no change for the checker (#4261)'
    return None


def run(cmd, cwd):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)


def codes_of(ironc, mode, d, where):
    """The errors of each cell of p.iron, by its number; '' for those outside."""
    r = run([ironc, 'check', '--borrow-check=' + mode, 'p.iron'], d)
    found = {}
    said = re.sub(r'\x1b\[[0-9;]*m', '', r.stdout + r.stderr)
    for m in re.finditer(r'error\[(E\d{4})\][^\n]*\n\s*--> [^\n:]*:(\d+):', said):
        at = [n for n, a, b in where if a <= int(m.group(2)) <= b]
        found.setdefault(at[0] if at else '', set()).add(m.group(1))
    if r.returncode != 0 and not found:
        found[''] = {'crash ' + said[-300:]}
    return found


def verdicts(job):
    """[(name, on, strict, how it ran, what it said)] for one unit."""
    value, place, cells, ironc, work = job
    d = os.path.join(work, f'{value}-{place}')
    os.makedirs(d)

    def write(some):
        text, where = unit(value, place, some)
        with open(os.path.join(d, 'p.iron'), 'w') as f:
            f.write(text)
        return where

    where = write(cells)
    codes = {mode: codes_of(ironc, mode, d, where) for mode in ('on', 'strict', 'off')}
    ran = {}
    good = [c for c in cells if c[1] not in codes['off']]
    write(good)
    b = run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], d)
    for _, n, _ in good:
        if b.returncode != 0:
            ran[n] = ('nobuild', (b.stdout + b.stderr)[-300:])
            continue
        r = run(['./p', str(n)], d)
        said = r.stdout + r.stderr
        ended = re.search(r'^end -?\d+ ended (\d)$', said, re.M)
        if r.returncode != 0 and 'iron: ' in said:
            how = 'stop'
        elif r.returncode == 0 and ended:
            how = 'late' if ended.group(1) == '1' else 'runs'
            # (Taking a tuple apart makes a copy, which is ended there.)
            how = 'runs' if value == 'tuple' else how
        else:
            how = 'odd'
        ran[n] = (how, said[-200:])
    shutil.rmtree(d, ignore_errors=True)

    def text(mode, n):
        return ' '.join(sorted(codes[mode].get(n, set()) | codes[mode].get('', set()))) or 'ok'
    return [(name, text('on', n), text('strict', n)) + ran.get(n, ('refused by every build', ''))
            for name, n, _ in cells]


def main():
    args = sys.argv[1:]
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 2
    only = args[args.index('--only') + 1] if '--only' in args else ''
    units, total = [], 0
    for v in VALUES:
        for p in PLACES:
            cells = []
            for c in CHANGES:
                for r in ROUTES:
                    name = f'{v}-{p}-{c}-{r}'
                    one = cell(v, p, c, r, len(cells) + 1)
                    if one and only in name:
                        cells.append((name, len(cells) + 1, one))
            if cells:
                units.append((v, p, cells, ironc, work))
                total += len(cells)
    if '--part' in args:
        k, n = (int(x) for x in args[args.index('--part') + 1].split('/'))
        units = units[k::n]
        total = sum(len(u[2]) for u in units)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    bad, left, tally = [], 0, {}
    with ThreadPoolExecutor(jobs) as pool:
        for name, on, strict, how, said in (x for xs in pool.map(verdicts, units) for x in xs):
            want = 'E0377' if how in ('stop', 'late') else 'ok'
            kind = f'{how}, {"accepted" if on == "ok" else "refused"}'
            tally[kind] = tally.get(kind, 0) + 1
            if '-v' in args:
                print(name, on, strict, how)
            right = how in ('stop', 'late', 'runs') and on == strict == want
            why = known(*name.split('-'))
            if why and not right:
                left += 1
            elif why:
                bad.append(f'{name}: listed in known() ({why}), and right now: take it out')
            elif not right:
                bad.append(f'{name}: on {on}, strict {strict}, the run: {how} {said!r}')
    for line in bad:
        print('FAIL', line)
    for kind, n in sorted(tally.items()):
        print(f'{n:5} {kind}')
    if bad:
        print(f'{len(bad)} of {total} programs are wrong')
        return 1
    print(f'operand_ended_part_matrix OK ({total} programs, {left} known)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
