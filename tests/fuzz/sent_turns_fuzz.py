#!/usr/bin/env python3
"""Random loops that send objects on a channel, against the same loop run here
(#4026).

    for i in range(4) { if i % 2 == 0 { ch.send(xs[i / 2]) } }

Each program is written once, as a tree, and used twice: as Iron, and run here
one turn after the other, with a number for each object. When one object is sent
twice, two threads may take it, and the program must be refused (E0379). When
none is, it is correct. The first is a hole when it is accepted. The second,
refused, is a refusal too many: they are counted, and `--over N` is how many are
known to be.

    sent_turns_fuzz.py IRONC [--seeds A-B] [--jobs N] [--over N] [--keep DIR] [-v]

`--against OLD` adds conditions that a function answers, which the rule does not
look into. What such a loop sends is not known, so not every race is seen: a hole
is then one that the compiler OLD refuses and IRONC accepts.
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

HEAD = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
object Nd {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
}
func snd(ch: shared Channel[shared Acc], a: shared Acc) { ch.send(a) }
func ok(n: Int) -> Bool { return n % 3 != 1 }
func each(ch: shared Channel[shared Acc], xs: [shared Acc], n: Int) { for i in range(n) { ch.send(xs[i]) } }
'''
PER_FILE = 40


class Bad(Exception):
    """The program stops: a number that is out of the list."""


class Leave(Exception):
    pass


class Next(Exception):
    pass


class Return(Exception):
    pass


class Case:
    def __init__(self, seed, opaque=False):
        self.opaque = opaque
        self.r = random.Random(seed * 7919 + 13)
        self.names = 0
        self.nums, self.loops = [], []
        self.text = self.make()

    # A statement is (lines, run): `run(e)` does it on the variables `e`.
    def fresh(self, e):
        e['#'] += 1
        return e['#']

    def name(self, p):
        self.names += 1
        return f'{p}{self.names}'

    def num(self, depth=0):
        r = self.r
        pick = r.random()
        if self.nums and pick < 0.5:
            n = r.choice(self.nums)
            return n, lambda e: e[n]
        if pick < 0.62:
            c = r.randrange(4)
            return str(c), lambda e: c
        if pick < 0.68:
            return '(xs.len() - 1)', lambda e: len(e['xs']) - 1
        if depth > 1:
            return '1', lambda e: 1
        a, b, op = self.num(depth + 1), self.num(depth + 1), r.choice('+%/*-%')
        if op in '%/':
            m = r.randrange(1, 5)
            b = (str(m), lambda e: m)
        fn = {'+': lambda x, y: x + y, '-': lambda x, y: x - y, '*': lambda x, y: x * y, '%': lambda x, y: x % y, '/': lambda x, y: x // y}[op]

        def run(e):
            x, y = a[1](e), b[1](e)
            if op in '%/' and x < 0:
                raise Bad
            return fn(x, y)
        return f'({a[0]} {op} {b[0]})', run

    def cond(self):
        r = self.r
        if self.opaque and r.random() < 0.5:
            t, n = self.num(1)

            def answer(e):
                x = n(e)
                if x < 0:
                    raise Bad
                return x % 3 != 1
            return f'ok({t})', answer
        if r.random() < 0.2:
            return 'not done', lambda e: not e['done']
        a, b, op = self.num(1), self.num(1), r.choice(['==', '==', '<', '>', '!='])
        fn = {'==': lambda x, y: x == y, '!=': lambda x, y: x != y, '<': lambda x, y: x < y, '>': lambda x, y: x > y}[op]
        return f'{a[0]} {op} {b[0]}', lambda e: fn(a[1](e), b[1](e))

    @staticmethod
    def at(e, i):
        if not 0 <= i < len(e['xs']):
            raise Bad
        return i

    def obj(self):
        """A place or a new object: (text, value)."""
        r = self.r
        pick = r.random()
        if pick < 0.4:
            return 'shared Acc(9)', self.fresh
        if pick < 0.6:
            t, n = self.num()
            return f'xs[{t}]', lambda e: e['xs'][self.at(e, n(e))]
        if pick < 0.75:
            return 'b.a', lambda e: e['b.a']
        o = r.choice(['o', 'p'])
        return o, lambda e: e[o]

    def send(self):
        r = self.r
        pick = r.random()
        if pick < 0.62:
            t, n = self.num()
            what, val = f'xs[{t}]', lambda e: e['xs'][self.at(e, n(e))]
        elif pick < 0.76:
            what, val = 'b.a', lambda e: e['b.a']
        elif pick < 0.9 or not self.items:
            what, val = r.choice([('o', lambda e: e['o']), ('p', lambda e: e['p'])])
        else:
            c = r.choice(self.items)
            what, val = c, lambda e: e[c]
        form = r.choice(['ch.send(%s)', 'ch.send(%s)', 'snd(ch, %s)'])
        lines = [form % what]
        if r.random() < 0.2:
            d = self.name('d')
            lines = [f'val {d} = {what}', form % d]
        return lines, lambda e: e['sent'].append(val(e))

    def change(self):
        r = self.r
        pick = r.random()
        if self.items:   # (A list is not changed in a loop over it.)
            pick = r.choice([0.1, 0.6, 0.72, 0.8, 0.9])
        if pick < 0.3 and self.vars:
            k = r.choice(self.vars)
            how = r.randrange(3)
            m = r.randrange(1, 5)
            if how == 0:
                return [f'{k} += 1'], lambda e: e.__setitem__(k, e[k] + 1)
            if how == 1:
                return [f'{k} = ({k} + 1) % {m}'], lambda e: e.__setitem__(k, (e[k] + 1) % m)
            return [f'if {k} == {m} {{ {k} = 0 }}'], lambda e: e.__setitem__(k, 0 if e[k] == m else e[k])
        if pick < 0.45:
            (t, n), (w, v) = self.num(), self.obj()

            def run(e):
                x = v(e)
                e['xs'][self.at(e, n(e))] = x
            return [f'xs[{t}] = {w}'], run
        if pick < 0.55:
            w, v = self.obj()
            return [f'xs.push({w})'], lambda e: e['xs'].append(v(e))
        if pick < 0.7:
            w, v = self.obj()
            return [f'b.a = {w}'], lambda e: e.__setitem__('b.a', v(e))
        if pick < 0.76:
            z = self.name('z')
            return [f'val {z} = b.a', f'b.a = {z}'], lambda e: None
        if pick < 0.86:
            return ['o = shared Acc(8)'], lambda e: e.__setitem__('o', self.fresh(e))
        if pick < 0.93:
            return ['done = true'], lambda e: e.__setitem__('done', True)
        return ['xs.reverse()'], lambda e: e['xs'].reverse()

    def leave(self):
        word, what = self.r.choice([('break', Leave), ('continue', Next), ('return', Return)])

        def run(e):
            raise what
        return [word], run

    @staticmethod
    def seq(parts):
        def run(e):
            for p in parts:
                p[1](e)
        return [line for p in parts for line in p[0]], run

    @staticmethod
    def ind(lines):
        return ['    ' + line for line in lines]

    def guarded(self, inner, last=False):
        c, v = self.cond()
        extra = [] if last else [self.leave()] if self.r.random() < 0.25 else [(['done = true'], lambda e: e.__setitem__('done', True))] if self.r.random() < 0.4 else []
        t, run = self.seq([inner] + extra)
        other = self.change() if self.r.random() < 0.2 else None

        def go(e):
            if v(e):
                run(e)
            elif other:
                other[1](e)
        return [f'if {c} {{'] + self.ind(t) + (['} else {'] + self.ind(other[0]) if other else []) + ['}'], go

    def body(self, depth):
        r, nums = self.r, list(self.nums)
        parts = [self.change() for _ in range(r.choice([0, 0, 0, 1]))]
        if r.random() < 0.15:
            j, (t, n) = self.name('j'), self.num()
            parts.append(([f'val {j} = {t}'], lambda e: e.__setitem__(j, n(e))))
            self.nums.append(j)
        inner = self.loop(depth + 1) if depth < 1 and r.random() < 0.25 else self.send()
        parts.append(self.guarded(inner) if r.random() < 0.35 else inner)
        parts += [self.change() for _ in range(r.choice([0, 0, 1, 1, 2]))]
        if r.random() < 0.1:
            parts.append(self.guarded(self.leave(), True))
        self.nums = nums
        return self.seq(parts)

    def loop(self, depth=0):
        r = self.r
        kind = r.random()
        n = r.randrange(1, 5)
        if kind < 0.7:
            i = self.name('i')
            self.nums.append(i)
            t, run = self.body(depth)
            self.nums.remove(i)
            turns = lambda e: [(i, x) for x in range(n)]
            head = f'for {i} in range({n}) {{'
        elif kind < 0.85:
            c = self.name('c')
            self.items.append(c)
            t, run = self.body(depth)
            self.items.remove(c)
            turns = lambda e: [(c, x) for x in list(e['xs'])]
            head = f'for {c} in xs {{'
        else:
            q = self.name('q')
            self.nums.append(q)
            t, run = self.body(depth)
            self.nums.remove(q)

            def loop(e):
                e[q] = 0
                while e[q] < n:
                    e[q] += 1
                    try:
                        run(e)
                    except Leave:
                        return
                    except Next:
                        pass
            return [f'var {q} = 0', f'while {q} < {n} {{', f'    {q} += 1'] + self.ind(t) + ['}'], loop

        def go(e):
            for name, x in turns(e):
                e[name] = x
                try:
                    run(e)
                except Leave:
                    return
                except Next:
                    pass
        return [head] + self.ind(t) + ['}'], go

    def make(self):
        r = self.r
        self.items = []
        self.vars = ['k']
        self.nums = ['k']
        items = [r.choice(['shared Acc(1)'] * 5 + ['o', 'p']) for _ in range(r.randrange(1, 5))]
        parts = [self.loop()]
        if r.random() < 0.12:
            m = r.randrange(1, 4)

            def callee(e):
                for i in range(m):
                    e['sent'].append(e['xs'][self.at(e, i)])
            parts = [([f'each(ch, xs, {m})'], callee)]
        lines, run = self.seq(parts)

        def whole():
            e = {'#': 2, 'o': 1, 'p': 2, 'k': 0, 'done': False, 'sent': []}
            e['b.a'] = self.fresh(e)
            e['xs'] = [e[x] if x in 'op' else self.fresh(e) for x in items]
            try:
                run(e)
            except Return:
                pass
            return e['sent']
        try:
            sent = whole()
        except Bad:
            self.twice = None
        else:
            self.twice = len(sent) != len(set(sent))
        head = ['var o = shared Acc(0)', 'val p = shared Acc(0)', f'var xs: [shared Acc] = [{", ".join(items)}]', 'val b = shared Nd(shared Acc(2))',
                'var k = 0', 'var done = false']
        text = '\n'.join(self.ind(head + lines))
        return text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--seeds', default='1-600')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--over', type=int, default=-1)
    ap.add_argument('--keep')
    ap.add_argument('--against')
    ap.add_argument('-v', action='store_true')
    a = ap.parse_args()
    first, last = map(int, a.seeds.split('-'))
    cases = [(s, c) for s in range(first, last + 1) for c in [Case(s, bool(a.against))] if c.twice is not None]
    worse = []
    with tempfile.TemporaryDirectory(prefix='sent_turns_') as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)

        def one(at):
            part = cases[at:at + PER_FILE]
            text, line, where = HEAD, HEAD.count('\n'), []
            for seed, c in part:
                t = f'func f{seed}(ch: shared Channel[shared Acc]) {{\n{c.text}\n}}\n'
                where.append((line + 1, line + t.count('\n'), seed, c))
                text += t
                line += t.count('\n')
            text += 'func work(ch: shared Channel[shared Acc]) -> Int {\n    val a = ch.recv()\n    a.v += 1\n    return a.v\n}\nfunc main() {\n    val ch = shared Channel[shared Acc](64)\n' \
                    '    val t = spawn("t") { return work(ch) }\n    val u = spawn("u") { return work(ch) }\n' + ''.join(f'    f{s}(ch)\n' for s, _ in part) + '    println("{await t} {await u}")\n}\n'
            path = os.path.join(work, f'sent_turns_{part[0][0]}.iron')
            with open(path, 'w') as f:
                f.write(text)
            hits, other = read(a.ironc, path)
            if a.against:
                old, _ = read(a.against, path)
                worse.extend(w[2:] for w in where if not w[3].twice and any(w[0] <= h <= w[1] for h in hits) and not any(w[0] <= h <= w[1] for h in old))
                where = [w for w in where if not w[3].twice or any(w[0] <= h <= w[1] for h in old)]
            return [(seed, c, any(lo <= h <= hi for h in hits)) for lo, hi, seed, c in where], other

        def read(ironc, path):
            r = subprocess.run([ironc, 'check', path, '--borrow-check=on'], capture_output=True, text=True, timeout=300)
            out = r.stdout + r.stderr
            hits, other = set(), []
            for m in re.finditer(r'^error(?:\[(E\d+)\])?:(.*)\n\s*--> [^\n]*?:(\d+):\d+', out, re.M):
                if m[1] == 'E0379':
                    hits.add(int(m[3]))
                else:
                    other.append(f'{path}: {m[1]}{m[2]}')
            if r.returncode not in (0, 1) or (r.returncode and not hits and not other):
                other.append(f'{path}: exit {r.returncode}: {out[-300:]}')
            return hits, other
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            answers = list(pool.map(one, range(0, len(cases), PER_FILE)))
    holes, over, wrong, counts = [], [], [], {}
    for got, other in answers:
        wrong += other
        for seed, c, refused in got:
            counts[(c.twice, refused)] = counts.get((c.twice, refused), 0) + 1
            if c.twice and not refused:
                holes.append((seed, c))
            if refused and not c.twice:
                over.append((seed, c))
    for what, group in (('sent twice, and accepted', holes), ('correct, and refused', over), ('correct, and refused by this one alone', worse)):
        for seed, c in group[:None if a.v else 5 if what[0] == 's' else 0]:
            print(f'-- seed {seed}: {what}\n{c.text}')
    for w in wrong[:10]:
        print('-- not read:', w)
    print(f'sent_turns_fuzz: {len(cases)} programs; sent twice: {counts.get((True, True), 0)} refused, {len(holes)} accepted; '
          f'correct: {counts.get((False, False), 0)} accepted, {len(over)} refused')
    if a.against:
        print(f'{len(worse)} correct programs are refused and were not')
    return 1 if holes or wrong or (a.over >= 0 and len(over) > a.over) else 0


if __name__ == '__main__':
    sys.exit(main())
