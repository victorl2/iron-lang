#!/usr/bin/env python3
"""The turns of a parallel `for` run a callee that is an expression after the arguments (#4336).

`pick(k)(zero(k))` evaluates `zero(k)`, then `pick(k)`, then makes the call. Each cell is
a loop of four turns that writes to one page or more of a global list:

    read     the callee expression writes the page that X says, and the argument changes X
    held     the argument is X, the callee expression changes X, and what is called writes
             the page that its parameter says
    name     the callee is a `var`, and the argument gives it another function
    more     values that the argument makes, two arguments, and calls inside calls
    first    the callee is a field, which is read before the arguments

by where X is (a number, a field, behind a handle, in a list), how the callee is written,
and what the change does (each turn to its own page, all to one page, nothing).

The oracle is the program itself: all loops are built once without `parallel`, and each turn
prints the pages it writes. Two turns that write one page are a race, which every mode
refuses with E0380 or E0379; the other loops are correct, and accepted without the checker.

  turn_callee_matrix.py IRONC [--only TEXT] [--verdicts]
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''object Page {
    var n: Int
    init(n: Int) { self.n = n }
}
val pages: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3)]
object Cell {
    var n: Int
    init(n: Int) { self.n = n }
}
func hit(n: Int) -> Int {
    val p = pages[n]
    p.n += 1
    HIT
    return n
}
func half(n: Int) -> Int { return hit(n / 2) }
func done(n: Int) -> Int { return 0 }
func step(n: Int) -> func(Int) -> Int { return done }
func set_n(var x: Int, to: Int) -> Int {
    x = to
    return 0
}
func set_o(var x: Cell, to: Int) -> Int {
    x.n = to
    return 0
}
func set_h(x: shared Cell, to: Int) -> Int {
    x.n = to
    return 0
}
func set_l(var x: [Int], to: Int) -> Int {
    x[0] = to
    return 0
}
func none() -> Int { return 0 }
func swap(var f: func(Int) -> Int, to: func(Int) -> Int, n: Int) -> Int {
    f = to
    return n
}
func b_number(x: Int) -> Int { return hit(x) }
func b_object(x: Cell) -> Int { return hit(x.n) }
func b_handle(x: shared Cell) -> Int { return hit(x.n) }
func b_list(x: [Int]) -> Int { return hit(x[0]) }
func b_view(x: View[Int]) -> Int { return hit(x[0]) }
func b_pointer(x: *Cell) -> Int { return hit(x.n) }
func g_done(k: Int) -> func(Int) -> Int { return done }
func g_lambda(k: Int) -> func(Int) -> Int { return func(n: Int) -> Int { return hit(k) } }
object Maker {
    val f: func(Int) -> Int
    init() { self.f = done }
}
func make(k: Int) -> Maker { return Maker() }
object Picker {
    val k: Int
    init() { self.k = 0 }
    readonly func pick(n: Int) -> func(Int) -> Int { return done }
}
object Ender {
    val k: Int
    init(k: Int) { self.k = k }
    drop { val z = hit(self.k) }
}
func b_ender(x: Ender) -> Int { return 0 }
func p_ender(k: Int) -> func(Ender) -> Int { return b_ender }
interface Shown { readonly func num() -> Int }
object Num impl Shown {
    val k: Int
    init(k: Int) { self.k = k }
    readonly func num() -> Int { return self.k }
}
func b_shown(x: Shown) -> Int { return hit(x.num()) }
func p_shown(k: Int) -> func(Shown) -> Int { return b_shown }
func b_pointed(x: *Cell) -> Int { return 0 }
func p_pointed(k: Int) -> func(*Cell) -> Int { return b_pointed }
func look(x: *Cell) -> Int { return x.n }
nocopy object Only {
    var n: Int
    init(n: Int) { self.n = n }
}
object Wrap {
    var u: Only
    init(n: Int) { self.u = Only(n) }
}
func set_u(var x: Only, to: Int) -> Int {
    x = Only(to)
    return 0
}
func set_us(var x: [Only], to: Int) -> Int {
    x.set(0, Only(to))
    return 0
}
func set_all(var x: Cell, to: Int) -> Int {
    x = Cell(to)
    return 0
}
func b_only(x: Only) -> Int { return hit(x.n) }
func b_two(a: Int, b: Int) -> Int { return hit(a + b) }
func p_two(k: Int) -> func(Int, Int) -> Int { return b_two }
'''
# A value that the argument makes, two arguments, and calls inside calls.
MORE = {
    'made_ends': 'p_ender(SET)(Ender(k))',
    'made_ends_after': 'p_ender(0)(Ender(SET + k))',
    'made_interface': 'p_shown(SET)(Num(k))',
    'two_arguments': 'p_two(0)(SET, k)',
    'two_arguments_before': 'p_two(SET)(k, 0)',
    'two_arguments_callee': 'p_two(hit(k) * 0)(SET, k)',
    # (No turn is followed through a pointer, but what the callee does is seen.)
    'pointer_beside': 'p_pointed(hit(k) + SET)(o)',
    'pointer_beside_half': 'p_pointed(hit(k / 2) + SET)(o)',
    'pointer_read_beside': 'g_done(hit(k) + SET)(look(o) + 1)',
    'pointer_read_beside_half': 'g_done(hit(k / 2) + SET)(look(o) + 1)',
    'pointer_read_and_set': 'g_done(hit(k))(look(o) + SET)',
    'pointer_read_and_set_half': 'g_done(hit(k / 2))(look(o) + SET)',
    'pointer_on_the_way': 'p_pointed(hit(k))(os[SET])',
    'pointer_on_the_way_half': 'p_pointed(hit(k / 2))(os[SET])',
    'inside': 'g_done(hit(k))(g_done(hit(k))(SET))',
    'in_expression': '1 + g_done(hit(k))(SET) * 2',
}
TYPES = {'only': 'Only', 'number': 'Int', 'object': 'Cell', 'handle': 'shared Cell', 'list': '[Int]', 'view': 'View[Int]', 'pointer': '*Cell'}
for _b, _t in TYPES.items():
    HEAD += 'func p_%s(k: Int) -> func(%s) -> Int { return b_%s }\n' % (_b, _t, _b)
    HEAD += 'func q_%s(k: Int) -> func(Int) -> func(%s) -> Int { return p_%s }\n' % (_b, _t, _b)

# X: the line that makes it, how its number is read, the function that sets it and what that is given.
PLACES = {
    'number': ('var k = %s', 'k', 'set_n(k, %s)'),
    'field': ('var o = Cell(%s)', 'o.n', 'set_n(o.n, %s)'),
    'object': ('var o = Cell(%s)', 'o.n', 'set_o(o, %s)'),
    'handle': ('val h = shared Cell(%s)', 'h.n', 'set_h(h, %s)'),
    'replaced': ('var o = Cell(%s)', 'o.n', 'set_all(o, %s)'),
    'nocopy': ('var u = Only(%s)', 'u.n', 'set_u(u, %s)'),
    'nocopy_field': ('val w = shared Wrap(%s)', 'w.u.n', 'set_u(w.u, %s)'),
    'nocopy_element': ('var us = [Only(%s)]', 'us[0].n', 'set_us(us, %s)'),
    'list': ('var l = [%s, 0]', 'l[0]', 'set_l(l, %s)'),
}
# What X is at first, and what it is given (None: nothing changes it).
CHANGES = {'to_own': ('0', 'i'), 'to_one': ('i', '0'), 'own': ('i', None), 'one': ('0', None)}
# The callee that runs WORK, with a line before it.
READERS = {
    'call': ('', 'g_done(%s)'),
    'lambda': ('', 'g_lambda(%s)'),
    'method': ('val pk = Picker()', 'pk.pick(%s)'),
    'chain': ('', 'step(%s)'),
    'chain_late': ('', 'step(0)'),
    'element': ('val fs = [done, done, done, done]', 'fs[%s]'),
    'get': ('val fs = [done, done, done, done]', 'fs.get(%s)'),
}
# What is given in the argument, by where X is, and the function that is called with it.
HELD = {
    'number': [('k', 'number')],
    'field': [('o.n', 'number')],
    'object': [('o', 'object'), ('o', 'pointer'), ('o.n', 'number')],
    'replaced': [('o', 'object'), ('o.n', 'number')],
    'nocopy': [('u', 'only'), ('u.n', 'number')],
    'nocopy_field': [('w.u', 'only'), ('w.u.n', 'number')],
    'nocopy_element': [('us[0]', 'only'), ('us[0].n', 'number')],
    'handle': [('h', 'handle'), ('h.n', 'number')],
    'list': [('l', 'list'), ('l[0]', 'number'), ('l.view()', 'view')],
}
# A turn does not follow a pointer parameter (#4354).
GAPS = {'held-object-pointer-%s-%s' % c for c in itertools.product(('call', 'chain', 'element'), ('to_one', 'one'))}


def cells():
    for place, change in itertools.product(PLACES, CHANGES):
        line, read, setter = PLACES[place]
        at_first, to = CHANGES[change]
        sets = setter % to if to else 'none()'
        start = line % at_first
        for name, (before, callee) in READERS.items():
            work = read if name in ('lambda', 'chain_late') else 'hit(%s)' % read
            call = (callee % work if '%s' in callee else callee) + '(%s)' % sets
            if name == 'chain':
                call = 'step_of(%s)(0)(%s)' % (work, sets)
            if name == 'chain_late':
                call = 'step_of(0)(%s)(%s)' % (work, sets)
            yield 'read-%s-%s-%s' % (place, name, change), [start, before, call]
        # The object that the field is read out of is made before the arguments.
        yield 'first-%s-field-%s' % (place, change), [start, 'make(hit(%s)).f.copy()(%s)' % (read, sets)]
        for given, kind in HELD[place]:
            if kind == 'view' and to:   # E0370 on every build
                continue
            for name in ('call', 'chain', 'element'):
                callee = {'call': 'p_%s(%s)', 'chain': 'q_%s(0)(%s)', 'element': 'fs[%s]'}[name]
                callee = callee % sets if name == 'element' else callee % (kind, sets)
                before = 'val fs = [b_%s]' % kind if name == 'element' else ''
                yield 'held-%s-%s-%s-%s' % (place, kind, name, change), [start, before, '%s(%s)' % (callee, given)]
    for (name, call), change in itertools.product(MORE.items(), CHANGES):
        at_first, to = CHANGES[change]
        yield 'more-%s-%s' % (name, change), ['var k = ' + at_first, 'var o = Cell(0)', 'var os = [Cell(0)]', call.replace('SET', 'set_n(k, %s)' % to if to else 'none()')]
    for a, b in itertools.product(('hit', 'half', 'done'), repeat=2):
        yield 'name-%s-%s' % (a, b), ['var f: func(Int) -> Int = ' + a, 'f(swap(f, %s, i))' % b]
        yield 'name_copy-%s-%s' % (a, b), ['var f: func(Int) -> Int = ' + a, 'f.copy()(swap(f, %s, i))' % b]


HEAD += 'func step_of(n: Int) -> func(Int) -> func(Int) -> Int { return step }\n'


def body(lines, parallel):
    text = ''.join('        %s\n' % s for s in lines[:-1] if s)
    say = '' if parallel else '        println("turn")\n'
    return '    for i in range(4)%s {\n%s%s        val z = %s\n    }\n' % (' parallel' if parallel else '', say, text, lines[-1])


def head(hit):
    return HEAD.replace('    HIT\n', hit)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--only', default='')
    ap.add_argument('--verdicts', action='store_true')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    todo = [c for c in cells() if a.only in c[0]]
    with tempfile.TemporaryDirectory() as folder:
        src = head('    println("hit {n}")\n')
        src += ''.join('func cell_%d() {\n%s}\n' % (n, body(lines, False)) for n, (_, lines) in enumerate(todo))
        src += 'func main() {\n%s}\n' % ''.join('    println("cell")\n    cell_%d()\n' % n for n in range(len(todo)))
        path = os.path.join(folder, 'all.iron')
        with open(path, 'w') as f:
            f.write(src)
        p = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', path[:-5]], capture_output=True, text=True, timeout=600)
        if p.returncode:
            print('the loops without `parallel` do not build\n' + (p.stdout + p.stderr)[:4000])
            return 1
        p = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=60)
        ran = p.stdout.split('cell\n')[1:]
        if p.returncode or len(ran) != len(todo):
            print('the loops without `parallel` stop: %d of %d\n%s' % (len(ran), len(todo), p.stderr[:2000]))
            return 1

        def verdict(item):
            n, (name, lines) = item
            turns = [set(re.findall(r'hit (\d+)', t)) for t in ran[n].split('turn\n')[1:]]
            race = any(x & y for x, y in itertools.combinations(turns, 2))
            path = os.path.join(folder, 'c%d.iron' % n)
            text = head('') + 'func main() {\n%s    println("{pages[0].n}")\n}\n' % body(lines, True)
            with open(path, 'w') as f:
                f.write(text)
            said = []
            for mode in ('off', 'on'):
                p = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=' + mode, path], capture_output=True, text=True, timeout=120)
                codes = set(re.findall(r'error\[(E\d+)\]', p.stdout + p.stderr))
                said.append(codes if p.returncode else {'rc=0'} | codes if codes else codes)
            threads = {'E0379', 'E0380'}
            bad = []
            if len(turns) != 4:
                bad.append('%d turns ran' % len(turns))
            if race and not said[0]:
                bad.append('a race is accepted')
            if not race and said[0]:
                bad.append('a correct loop is refused')
            if said[0] - threads:
                bad.append('another error')
            if race and not said[1]:
                bad.append('a race is accepted with the checker')
            if name in GAPS:
                bad = [] if bad == ['a race is accepted'] else bad or ['listed as a gap, and right']
            return name, race, said, bad, body(lines, True)

        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            rows = list(pool.map(verdict, enumerate(todo)))
    failed = 0
    for name, race, said, bad, text in rows:
        if a.verdicts or bad:
            print('%-44s %-5s off %s on %s%s' % (name, 'race' if race else 'right', sorted(said[0]), sorted(said[1]), '' if not bad else '  FAIL: ' + '; '.join(bad)))
        if bad:
            print(text)
        failed += bool(bad)
    races = sum(r[1] for r in rows)
    print('turn_callee_matrix %s: %d races, %d correct loops, %d gaps, %d wrong' % (
        'FAILED' if failed or not rows else 'OK', races, len(rows) - races, len(GAPS), failed))
    return 1 if failed or not rows else 0


if __name__ == '__main__':
    sys.exit(main())
