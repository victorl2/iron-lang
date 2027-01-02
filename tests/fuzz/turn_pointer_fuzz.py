#!/usr/bin/env python3
"""Random turns that read through checked pointers, held against their run (#4354, #4364).

Each program has six functions with a `*Cell` and a `*Leg` parameter and twelve loops of four
turns. A turn makes objects, pointers to them and to their parts, and pointers out of pointers,
also ones that a function returns or that lie in an object, a list, a map or a `var`,
changes or replaces what these lead to (also under a running lambda, and behind a handle), and
writes pages whose numbers it reads through the pointers. The loops are built once without
`parallel`, and every turn prints the pages it writes: a loop where two turns write one page is a
race and must be refused with the checker off. No other loop may be refused for what two of its
turns do; one that writes a page whose number the text says is refused by an older rule, also
where no turn comes there, and that is only counted.

  turn_pointer_fuzz.py IRONC WORKDIR [--seed N] [--count N] [--jobs N]
"""
import argparse
import concurrent.futures
import itertools
import os
import random
import re
import subprocess
import sys

LOOPS = 12
HEAD = '''object Page {
    var n: Int
    init(n: Int) { self.n = n }
}
val pages: [shared Page] = [shared Page(0), shared Page(1), shared Page(2), shared Page(3)]
object Leg {
    var k: Int
    init(k: Int) { self.k = k }
}
object Cell {
    var n: Int
    var leg: Leg
    init(n: Int) {
        self.n = n
        self.leg = Leg((n + 1) % 4)
    }
    readonly func num() -> Int { return self.n }
    func bump() { self.n = (self.n + 1) % 4 }
    func my_leg() -> *Leg { return self.leg }
}
object Outer {
    var c: Cell
    var d: Cell
    init(n: Int) {
        self.c = Cell(n)
        self.d = Cell((n + 2) % 4)
    }
    func cell(n: Int) -> *Cell {
        if n % 2 == 0 { return self.c }
        val q: *Cell = self.d
        return same_cell(q)
    }
    func deep() -> *Leg { return self.d.my_leg() }
}
func hit(n: Int) -> Int {
    val p = pages[n]
    p.n += 1
    HIT
    return n
}
object Keep {
    var p: *Cell
    var q: *Cell
    init(p: *Cell, q: *Cell) {
        self.p = p
        self.q = q
    }
    readonly func num() -> Int { return self.p.n }
}
func same_cell(p: *Cell) -> *Cell { return p }
func one_cell(p: *Cell, q: *Cell, n: Int) -> *Cell {
    if n % 2 == 0 { return p }
    return q
}
func kept(p: *Cell, q: *Cell) -> Keep { return Keep(q, p) }
func reads(p: *Cell) -> func() -> Int { return func() -> Int { return p.n } }
func reads_leg(p: *Cell) -> func() -> Int {
    val q: *Cell = p
    return func() -> Int { return q.leg.k }
}
func put_in(var k: Keep, p: *Cell) { k.q = p }
func set_c(var x: Cell, to: Int) -> Int {
    x = Cell(to)
    return to
}
func set_n(var x: Int, to: Int) -> Int {
    x = to
    return to
}
'''
# `safe`: a name or a pointer that is there as long as the function is.
KINDS = ('safe', 'ints', 'cells', 'outs', 'pc', 'pl', 'clos', 'fs', 'handles', 'keeps', 'plists', 'pvars', 'readers')


def scope(**has):
    return {k: list(has.get(k, ())) for k in KINDS}


class Generator:
    def __init__(self, r):
        self.r = r
        self.count = 0

    def new(self, prefix):
        self.count += 1
        return prefix + str(self.count)

    def cell_place(self, e):
        all_ = e['cells'] + [x + '.c' for x in e['outs']] + [x + '.d' for x in e['outs']]
        return self.r.choice(all_) if all_ else None

    def cell(self, e):   # a pointer to a Cell, or the place of one
        place = self.cell_place(e)
        named = e['pc'] * 2 + ([place] * 2 if place else [])
        return self.r.choice(named + self.held(e))

    def held(self, e):   # a pointer that has no name
        r = self.r
        all_ = [x + r.choice(('.p', '.q')) for x in e['keeps']] + ['%s[%d]' % (x, r.randrange(2)) for x in e['plists']] + e['pvars']
        if e['outs'] and r.random() < 0.3:
            all_.append('%s.cell(%s)' % (r.choice(e['outs']), r.choice(e['ints'] + ['0', '1'])))
        if r.random() < 0.25:
            place = self.cell_place(e)
            known = e['pc'] + all_ + ([place] if place else [])
            if known:
                all_.append('same_cell(%s)' % r.choice(known) if r.random() < 0.5 else 'one_cell(%s, %s, %s)' % (r.choice(known), r.choice(known), r.choice(e['ints'] + ['0', '1'])))
        return all_

    def leg(self, e):
        place = self.cell_place(e)
        return self.r.choice(e['pl'] * 2 + [self.cell(e) + '.leg'] + ([place + '.my_leg()'] if place else []) + [x + '.deep()' for x in e['outs'][:1]])

    def page(self, e):
        return self.r.choice([self.cell(e) + '.n', self.leg(e) + '.k', self.cell(e) + '.num()'] + [x + '()' for x in e['readers'][-2:]])

    def number(self, e, depth=0):
        k = self.r.randrange(12)
        if k < 2:
            return str(self.r.randrange(4))
        if k < 5 and e['ints']:
            return self.r.choice(e['ints'])
        if k < 10:
            return self.page(e)
        if depth < 2:
            return '(%s + %s) %% 4' % (self.number(e, depth + 1), self.number(e, depth + 1))
        return '1'

    def call(self, e):
        if not e['fs']:
            return self.number(e)
        f = self.r.choice(e['fs'])
        last = self.r.choice(e['clos']) + '()' if e['clos'] and self.r.random() < 0.3 else self.number(e)
        return '%s(%s, %s, %s)' % (f if self.r.random() < 0.5 else '[%s][0]' % f, self.cell(e), self.leg(e), last)

    def change(self, e, place):
        k = self.r.randrange(5)
        if k == 2:
            return place + '.bump()'
        if k == 4:
            return 'val %s = set_c(%s, %s)' % (self.new('z'), place, self.number(e))
        return ('%s = Cell(%s)', '%s.n = %s', '', '%s.leg = Leg(%s)')[k] % (place, self.number(e))

    def block(self, e, count, indent, depth):
        r, lines = self.r, []
        e = {k: list(v) for k, v in e.items()}
        inner = indent + '    '
        for _ in range(count):
            k = r.randrange(24)
            place = self.cell_place(e)
            if k < 2:
                x = self.new('q')
                lines.append('val %s: *Cell = %s' % (x, self.cell(e)))
                e['pc'].append(x)
                e['safe'] += [x] * (depth == 0)
            elif k == 2:
                x = self.new('l')
                lines.append('val %s: *Leg = %s' % (x, self.leg(e)))
                e['pl'].append(x)
            elif k == 3:
                x = self.new('v')
                lines.append('val %s = %s' % (x, self.number(e)))
                e['ints'].append(x)
            elif k == 4:
                x = self.new('c')
                lines.append('var %s = Cell(%s)' % (x, self.number(e)))
                e['cells'].append(x)
                e['safe'] += [x] * (depth == 0)
            elif k == 5:
                x, handle = self.new('o'), r.random() < 0.4
                lines.append('var %s = %sOuter(%s)' % (x, 'shared ' if handle else '', self.number(e)))
                e['outs'].append(x)
                if handle:   # (one that is replaced ends, and a pointer into it stops the program)
                    lines.append('val keep_%s = %s' % (x, x))
                    e['handles'].append(x)
            elif k < 9 and place:
                lines.append(self.change(e, place))
            elif k == 9 and e['outs']:
                x = r.choice(e['outs'])
                lines.append('%s = %sOuter(%s)' % (x, 'shared ' if x in e['handles'] else '', self.number(e)))
                if x in e['handles']:
                    lines.append('val keep_%s = %s' % (self.new('o'), x))
            elif k == 10 and depth < 2:
                lines.append('if %s == %s {\n%s\n%s}' % (self.number(e), self.number(e), self.block(e, r.randrange(1, 4), inner, depth + 1), indent))
            elif k == 11 and depth < 2:
                x = self.new('j')
                lines.append('for %s in range(%d) {\n%s\n%s}' % (x, r.choice([2, 3]), self.block(dict(e, ints=e['ints'] + [x]), r.randrange(1, 4), inner, depth + 1), indent))
            elif k == 12 and place and depth == 0:
                x = self.new('g')
                seen = dict(e, plists=[y for y in e['plists'] if y.startswith('pa')])   # (a lambda may not keep a list that grows)
                does = r.choice(['%s = Cell(%s)', '%s.n = %s']) % (place, self.number(seen)) if r.random() < 0.7 else 'val w = 0'
                lines.append('val %s = func() -> Int {\n%s%s\n%sreturn %s\n%s}' % (x, inner, does, inner, self.number(seen), indent))
                e['clos'].append(x)
            elif k == 16:
                made = r.choice(['Keep', 'Keep', 'kept', 'shared Keep'])
                x = self.new('ks' if made == 'shared Keep' else 'k')
                lines.append('var %s = %s(%s, %s)' % (x, made, self.cell(e), self.cell(e)))
                e['keeps'].append(x)
            elif k == 17:
                fixed = r.random() < 0.5
                x = self.new('pa' if fixed else 'ps')
                lines.append('var %s: [*Cell%s] = [%s, %s]' % (x, '; 2' if fixed else '', self.cell(e), self.cell(e)))
                e['plists'].append(x)
            elif k == 18:
                x = self.new('pv')
                lines.append('var %s: *Cell = %s' % (x, self.cell(e)))
                e['pvars'].append(x)
            elif k in (19, 20) and e['keeps'] + e['plists'] + e['pvars']:
                # (one of a block that is done would stop the program: only what was there before the block)
                safe = [c for c in e['safe'] if c]
                to = r.choice([x + '.q' for x in e['keeps']] + ['%s[%d]' % (x, r.randrange(2)) for x in e['plists']] + e['pvars'])
                own = [x for x in e['keeps'] if not x.startswith('ks')]
                lines.append('%s = %s' % (to, r.choice(safe)) if r.random() < 0.7 or not own else 'put_in(%s, %s)' % (r.choice(own), r.choice(safe)))
            elif k == 21 and e['keeps']:
                of = r.choice(e['keeps'])
                x = self.new('ks' if of.startswith('ks') else 'k')
                lines.append('var %s = %s' % (x, of))
                e['keeps'].append(x)
            elif k == 22 and e['plists']:
                x = self.new('w')
                lines.append('var %s = 0\n%sfor u in %s { %s = u.n }' % (x, indent, r.choice(e['plists']), x))
                e['ints'].append(x)
            elif k == 23:
                x = self.new('rd')
                lines.append('val %s = %s(%s)' % (x, r.choice(['reads', 'reads_leg']), self.cell(e)))
                e['readers'].append(x)
            elif k == 13 and e['clos']:
                lines.append('val %s = %s()' % (self.new('z'), r.choice(e['clos'])))
            else:
                x = self.new('z')
                lines.append('val %s = %s' % (x, self.call(e)))
                e['ints'].append(x)
            if r.random() < 0.12:
                lines.append('val %s = hit(%s)' % (self.new('z'), self.page(e)))
        return '\n'.join(indent + s for s in lines)


def program(seed):
    r = random.Random(seed)
    g = Generator(r)
    functions, names = '', []
    for i in range(6):
        e = scope(ints=['n'], pc=['p'], pl=['l'], fs=names, safe=['p'])
        body = g.block(e, r.randrange(1, 4), '    ', 1)
        gives = 'hit(%s)' % g.page(e) if r.random() < 0.34 else g.number(e)
        functions += 'func f%d(p: *Cell, l: *Leg, n: Int) -> Int {\n%s\n    return %s\n}\n' % (i, body, gives)
        names.append('f%d' % i)
    loops = [g.block(scope(ints=['i'], cells=['c0'], fs=names, safe=['c0']), r.randrange(2, 8), '        ', 0) +
             '\n        val last = hit(%s)' % r.choice(['c0.n', 'c0.leg.k']) for _ in range(LOOPS)]
    return functions, loops


def loop(i, text, parallel):
    return 'func cell_%d() {\n    for i in range(4)%s {\n%s        var c0 = Cell(i)\n%s\n    }\n}\n' % (
        i, ' parallel' if parallel else '', '' if parallel else '        println("turn")\n', text)


def run(ironc, work, seed):
    functions, loops = program(seed)
    calls = ''.join('    println("cell")\n    cell_%d()\n' % i for i in range(LOOPS))
    main = 'func main() {\n%s}\n' % calls
    text, at = HEAD.replace('HIT', 'val u = 0') + functions, []
    for i, one in enumerate(loops):
        at.append(text.count('\n') + 1)
        text += loop(i, one, True)
    at.append(text.count('\n') + 1)
    checked, built = (os.path.join(work, 's%d_%s' % (seed, x)) for x in ('turns', 'serial'))
    with open(checked + '.iron', 'w') as f:
        f.write(text + main)
    with open(built + '.iron', 'w') as f:
        f.write(HEAD.replace('HIT', 'println("hit {n}")') + functions + ''.join(loop(i, one, False) for i, one in enumerate(loops)) + main)
    p = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=off', checked + '.iron'], capture_output=True, text=True, timeout=120)
    found = re.findall(r'error\[(E\d+)\]([^\n]*)\n\s*--> [^:]*:(\d+)', p.stdout + p.stderr)
    bad = ['%s at line %s' % (x[0], x[2]) for x in found if x[0] not in ('E0379', 'E0380') or not at[0] <= int(x[2]) < at[-1]]
    if (p.returncode != 0) != bool(found) or p.returncode not in (0, 1):
        bad.append('the check ended with %d: %s' % (p.returncode, (p.stdout + p.stderr)[-500:]))
    p = subprocess.run([ironc, 'build', '--borrow-check=off', built + '.iron', '-o', built], capture_output=True, text=True, timeout=240)
    if p.returncode:
        return seed, 0, 0, 0, bad + ['the loops without `parallel` do not build: ' + (p.stdout + p.stderr)[:500]]
    p = subprocess.run([built], capture_output=True, text=True, timeout=60)
    ran = p.stdout.split('cell\n')[1:]
    if p.returncode or len(ran) != LOOPS:
        bad.append('the loops without `parallel` stop: ' + p.stderr[:500])
    races = older = 0
    for i, said in enumerate(ran):
        turns = [set(re.findall(r'hit (\d)', t)) for t in said.split('turn\n')[1:]]
        race = any(x & y for x, y in itertools.combinations(turns, 2))
        refused = [says for _, says, line in found if at[i] <= int(line) < at[i + 1]]
        races += race
        if refused and not race and not any(re.search(r'turns \d+ and \d+', x) for x in refused):
            older += 1
        elif race != bool(refused):
            bad.append('%s (line %d)' % ('a race is accepted' if race else 'a correct loop is refused', at[i]))
    os.remove(built)
    if not bad:
        os.remove(built + '.iron')
        os.remove(checked + '.iron')
    return seed, races, len(ran) - races, older, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--count', type=int, default=40)
    ap.add_argument('--jobs', type=int, default=2)
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    ironc = os.path.abspath(a.ironc)
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        rows = list(pool.map(lambda seed: run(ironc, a.work, seed), range(a.seed, a.seed + a.count)))
    failed = [r for r in rows if r[4]]
    for seed, _, _, _, bad in failed:
        print('seed %d (%s): %s' % (seed, os.path.join(a.work, 's%d_turns.iron' % seed), '; '.join(bad)))
    print('turn_pointer_fuzz %s: %d programs, %d races, %d correct loops (%d refused by the older rule), %d programs wrong' % (
        'FAILED' if failed or not rows else 'OK', len(rows), sum(r[1] for r in rows), sum(r[2] for r in rows), sum(r[3] for r in rows), len(failed)))
    return 1 if failed or not rows else 0


if __name__ == '__main__':
    sys.exit(main())
