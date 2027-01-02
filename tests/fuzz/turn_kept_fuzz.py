#!/usr/bin/env python3
"""Random turns whose calls are given values that something changes on the way (#4357).

A turn has a few values (a number, an object, one with a list, an interface value, a
`nocopy` object, lists, and the same behind a handle) and makes calls that are given two or
three of them, or parts of them. Later arguments, the callee and what it calls change the
values: a field, an element, all of it, one more element. Each function writes the pages
that its parameters say.

The oracle is the program itself, as in turn_kept_matrix.py: it is run without `parallel`
and prints what each turn writes. Two turns that write one page are a race, which
`--borrow-check=off` must refuse; any other loop is correct, and must be accepted.

  turn_kept_fuzz.py IRONC [--seeds A-B] [--verbose]
"""
import argparse
import concurrent.futures
import itertools
import os
import random
import re
import subprocess
import sys
import tempfile

HEAD = '''object Page {
    var n: Int
    init() { self.n = 0 }
}
val pages: [shared Page] = [PAGES]
func hit(n: Int) -> Int {
    val p = pages[n]
    p.n += 1
    HIT
    return 0
}
interface Num {
    readonly func num() -> Int
    func put(n: Int)
}
object Cell impl Num {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
    readonly func seen(z: Int) -> Int { return self.n }
    func see(z: Int) -> Int { return hit(self.n) }
}
object Far impl Num {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var n: Int
    init(n: Int) {
        self.a = 0
        self.b = 0
        self.c = 0
        self.d = 0
        self.n = n
    }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
}
nocopy object Only {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func seen(z: Int) -> Int { return self.n }
    func see(z: Int) -> Int { return hit(self.n) }
}
object All {
    var n: Int
    var c: Cell
    var l: [Int]
    var i: Num
    var u: Only
    var m: Mid
    var f: [Cell; 2]
    init(n: Int) {
        self.m = Mid(n)
        self.f = [Cell(n), Cell(n)]
        self.n = n
        self.c = Cell(n)
        self.l = [n]
        self.i = Cell(n)
        self.u = Only(n)
    }
}
object Mid {
    var c: Cell
    var l: [Int]
    init(n: Int) {
        self.c = Cell(n)
        self.l = [n]
    }
}
enum Kind {
    Is(Int),
    Other
}
func of_kind(k: Kind) -> Int {
    match k {
        Kind.Is(n) -> { return n }
        Kind.Other -> { return 3 }
    }
}
func maybe(c: Cell?) -> Int {
    if c != null { return c.n }
    return 3
}
func total(l: [Int]) -> Int {
    var s = 0
    for e in l { s += e }
    return s
}
'''
# The types, how each is made with the number N, how it is changed to have it, and read.
TYPES = {
    'Int': ('N', ['X = N'], ['X']),
    'Cell': ('Cell(N)', ['X.n = N', 'X = Cell(N)', 'X.put(N)'], ['X.n', 'X.num()']),
    'Num': ('Cell(N)', ['X.put(N)', 'X = Cell(N)', 'X = Far(N)'], ['X.num()']),
    'Only': ('Only(N)', ['X.n = N', 'X = Only(N)'], ['X.n']),
    '[Int]': ('[N]', ['X[0] = N', 'X.push(N)', 'X.push(N)'], ['X[0]', 'X[X.len() - 1]', 'X.len()', 'total(X)']),
    '[Cell]': ('[Cell(3), Cell(N)]', ['X[1].n = N', 'X[1] = Cell(N)', 'X.push(Cell(N))'], ['X[1].n', 'X[X.len() - 1].n', 'X.len()']),
    'Cell?': ('Cell(N)', ['X = Cell(N)'], ['maybe(X)']),
    'Kind': ('Kind.Is(N)', ['X = Kind.Is(N)'], ['of_kind(X)']),
    '[Cell; 2]': ('[Cell(N), Cell(N)]', ['X[0].n = N', 'X[1] = Cell(N)', 'X = [Cell(N), Cell(N)]'], ['X[0].n', 'X[1].n']),
    'Mid': ('Mid(N)', ['X.c.n = N', 'X.c = Cell(N)', 'X.l.push(N)'], ['X.c.n', 'X.l[X.l.len() - 1]', 'X.l.len()']),
}
# A part of one that a `var` parameter or a method may be given.
PARTS = {'Cell': [('X.n', 'Int')], 'Mid': [('X.c', 'Cell'), ('X.c.n', 'Int')], '[Cell; 2]': [('X[0]', 'Cell'), ('X[1].n', 'Int')]}
FIELDS = {'Int': 'n', 'Cell': 'c', '[Int]': 'l', 'Num': 'i', 'Only': 'u', 'Mid': 'm', '[Cell; 2]': 'f'}


class Turn:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.made, self.names = [], 0
        self.body = []
        self.places = []

    def pick(self, xs):
        return self.r.choice(list(xs))

    def name(self, what):
        self.names += 1
        return '%s%d' % (what, self.names)

    def number(self):
        return self.pick(['i', 'i', 'i', '0', '1', 'i + 1'])

    def change(self, kind):
        """A function that changes its `var` parameter."""
        f = self.name('set')
        do = self.pick(TYPES[kind][1]).replace('X', 'x').replace('N', 'to')
        self.made.append('func %s(var x: %s, to: Int) -> Int {\n    %s\n    return 0\n}\n' % (f, kind, do))
        return f

    def callee(self, kinds, depth):
        """A function with a parameter of each kind, a number, and a handle to what it may change."""
        f = self.name('call')
        kinds = ['Num' if k == 'Cell' and self.r.random() < 0.4 else k for k in kinds]
        lines = []
        params = ['x%d' % k for k in range(len(kinds))]

        def write():
            k = self.r.randrange(len(kinds))
            kind = kinds[k]
            if depth < 2 and self.r.random() < 0.25:
                at = self.callee([kind], depth + 1)
                lines.append('hit_of(%s(%s, 0, a, k))' % (at, params[k]))
            else:
                lines.append('hit_of(hit(%s))' % self.pick(TYPES[kind][2]).replace('X', params[k]))

        for _ in range(self.r.randint(1, 3)):
            if self.r.random() < 0.3:
                kind = self.pick(FIELDS)
                lines.append('hit_of(%s(a.%s, k))' % (self.change(kind), FIELDS[kind]))
            else:
                write()
        write()
        self.made.append('func %s(%s, z: Int, a: shared All, k: Int) -> Int {\n%s    return 0\n}\n' % (
            f, ', '.join('%s: %s' % (p, t) for p, t in zip(params, kinds)), ''.join('    %s\n' % s for s in lines)))
        return f

    def shape(self):
        for kind in self.r.sample(list(TYPES), 3):
            v = self.name('v')
            self.body.append('var %s: %s = %s' % (v, kind, re.sub(r'\bN\b', self.number(), TYPES[kind][0])))
            self.places.append((v, kind))
        self.body.append('val a = shared All(%s)' % self.number())
        for kind, field in FIELDS.items():
            self.places.append(('a.' + field, kind))
        for _ in range(self.r.randint(1, 2)):
            given = self.r.sample(self.places, self.r.randint(1, 2))
            last = []
            for _ in range(self.r.randint(1, 2)):
                place, kind = self.pick(given) if self.r.random() < 0.8 else self.pick(self.places)
                last.append('%s(%s, %s)' % (self.change(kind), place, self.number()))
            whole, kind = given[0]
            if kind in PARTS and self.r.random() < 0.5:   # a part that is given by its place, and all of it is changed
                part, of = self.pick(PARTS[kind])
                part = part.replace('X', whole)
                if of == 'Cell' and self.r.random() < 0.5:
                    self.body.append('hit_of(%s.see(%s(%s, %s)))' % (part, self.change(kind), whole, self.number()))
                    continue
                f = self.name('by')
                self.made.append('func %s(var x: %s, z: Int) -> Int { return hit(%s) }\n' % (f, of, self.pick(TYPES[of][2]).replace('X', 'x')))
                self.body.append('hit_of(%s(%s, %s(%s, %s)))' % (f, part, self.change(kind), whole, self.number()))
                continue
            on = [p for p in given if p[1] in ('Cell', 'Only')]
            if on and self.r.random() < 0.25:
                call = self.pick(['hit(%s.seen(%s))', '%s.see(%s)']) % (on[0][0], ' + '.join(last))
            else:
                f = self.callee([k for _, k in given], 0)
                args = ', '.join(p for p, _ in given)
                call = '%s(%s, %s, a, %s)' % (f, args, ' + '.join(last), self.number())
                if self.r.random() < 0.3:   # the callee makes the change, after the arguments
                    types = re.search(r'func %s\((.*)\) -> Int' % f, ''.join(self.made)).group(1)
                    types = ', '.join(t.split(': ')[1] for t in types.split(', '))
                    self.made.append('func of_%s(z: Int) -> func(%s) -> Int { return %s }\n' % (f, types, f))
                    call = 'of_%s(%s)(%s, 0, a, %s)' % (f, ' + '.join(last), args, self.number())
            self.body.append('hit_of(%s)' % call if self.r.random() < 0.8 else 'for r in range(2) { hit_of(%s) }' % call)
        return self

    def text(self, parallel):
        head = HEAD.replace('PAGES', ', '.join(['shared Page()'] * 24)).replace('    HIT\n', '' if parallel else '    println("hit {n}")\n')
        return '%s%sfunc hit_of(n: Int) {}\nfunc main() {\n    for i in range(4)%s {\n%s%s    }\n    println("{pages[0].n}")\n}\n' % (
            head, ''.join(self.made), ' parallel' if parallel else '', '' if parallel else '        println("turn")\n',
            ''.join('        %s\n' % s for s in self.body))


def look(ironc, folder, seed):
    t = Turn(seed).shape()
    serial, turns = (os.path.join(folder, '%s%d' % (n, seed)) for n in ('s', 't'))
    for path, parallel in ((serial, False), (turns, True)):
        with open(path + '.iron', 'w') as f:
            f.write(t.text(parallel))
    p = subprocess.run([ironc, 'build', '--borrow-check=off', serial + '.iron', '-o', serial], capture_output=True, text=True, timeout=300)
    if p.returncode:
        return seed, 'does not build', p.stdout + p.stderr
    p = subprocess.run([serial], capture_output=True, text=True, timeout=60)
    os.remove(serial)
    if p.returncode:
        return seed, 'stops' if 'is in use' in p.stderr or 'out of' in p.stderr else 'fails', p.stderr
    wrote = [set(re.findall(r'hit (\d+)', x)) for x in p.stdout.split('turn\n')[1:]]
    race = any(x & y for x, y in itertools.combinations(wrote, 2))
    p = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=off', turns + '.iron'], capture_output=True, text=True, timeout=300)
    codes = set(re.findall(r'error\[(E\d+)\]', p.stdout + p.stderr))
    if p.returncode not in (0, 1) or codes - {'E0379', 'E0380'} or (p.returncode == 1) != bool(codes):
        return seed, 'another error', p.stdout + p.stderr
    if race != bool(codes):
        return seed, 'a race is accepted' if race else 'a correct loop is refused', t.text(True)[len(HEAD):] + ' '.join(str(sorted(w)) for w in wrote)
    return seed, 'race' if race else 'right', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--seeds', default='1-150')
    ap.add_argument('--verbose', action='store_true')
    a = ap.parse_args()
    first, last = map(int, a.seeds.split('-'))
    ironc = os.path.abspath(a.ironc)
    count = {}
    with tempfile.TemporaryDirectory() as folder, concurrent.futures.ThreadPoolExecutor(int(os.environ.get('IRON_TEST_JOBS', '4'))) as pool:
        for seed, is_, text in pool.map(lambda s: look(ironc, folder, s), range(first, last + 1)):
            count[is_] = count.get(is_, 0) + 1
            if is_ not in ('race', 'right', 'stops'):
                print('seed %d: %s' % (seed, is_))
                if a.verbose:
                    print(text[:6000])
    bad = sum(n for k, n in count.items() if k not in ('race', 'right', 'stops'))
    ok = not bad and count.get('race') and count.get('right')
    print('turn_kept_fuzz %s: %s' % ('OK' if ok else 'FAILED', ', '.join('%d %s' % (n, k) for k, n in sorted(count.items()))))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
