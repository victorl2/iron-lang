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

    sent_turns_fuzz.py IRONC [--seeds A-B] [--more] [--jobs N] [--over N] [--keep DIR] [-v]

`--against OLD` adds conditions that a function answers, which the rule does not
look into. What such a loop sends is not known, so not every race is seen: a hole
is then one that the compiler OLD refuses and IRONC accepts. With `--more`, so is
one with a call that the rule does not read (in an expression, or recursive) or a
`drop` block: what these may have changed is not known after them, and the program
may be accepted as it was.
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
MORE = '''func put_at(var xs: [shared Acc], i: Int, j: Int) { xs[i] = xs[j] }
func grow(var xs: [shared Acc], a: shared Acc) { xs.push(a) }
func grow_new(var xs: [shared Acc], n: Int) { for i in range(n) { xs.push(shared Acc(i)) } }
func give(n: shared Nd, a: shared Acc) { n.a = a }
func pass_on(n: shared Nd, m: shared Nd) {
    val x = m.a
    give(n, x)
}
func pick(xs: [shared Acc], i: Int) -> shared Acc { return xs[i] }
func both(a: shared Acc) -> [shared Acc] { return [a, shared Acc(1), a] }
func other(i: Int) -> shared Acc {
    if i > 1 { return shared Acc(i) }
    return shared Acc(0)
}
func each_of(ch: shared Channel[shared Acc], xs: [shared Acc], n: Int) { each(ch, xs, n) }
func num(n: shared Nd, a: shared Acc) -> Int {
    n.a = a
    return 1
}
func down(n: shared Nd, a: shared Acc, k: Int) {
    if k > 0 {
        down(n, a, k - 1)
        return
    }
    n.a = a
}
object Dd {
    val n: shared Nd
    val a: shared Acc
    drop { self.n.a = self.a }
}
'''
METHODS = '''    func renew(i: Int) { self.a = shared Acc(i) }
    func keep(a: shared Acc) {
        val old = self.a
        self.a = a
        if old.v < 0 { println("no") }
    }
'''
INIT = '    init(a: shared Acc) { self.a = a }\n'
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
    unread = False   # it has code that the rule does not read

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


class More(Case):
    """As above, with what else changes a list or a field: the other methods of a
    list, functions and methods, a second name of an object, objects that lead to
    others, and `forEach`."""

    def new_box(self, e, a):
        return {'id': self.fresh(e), 'a': a}

    def place(self):
        """A `shared Nd`: (text, value)."""
        r = self.r
        if r.random() < 0.6:
            n = r.choice(['b', 'c', 'e'])
            return n, lambda e: e[n]
        t, n = self.num()
        return f'ns[{t}]', lambda e: self.of(e['ns'], n(e))

    @staticmethod
    def of(items, i):
        if not 0 <= i < len(items):
            raise Bad
        return items[i]

    def obj(self):
        r = self.r
        pick = r.random()
        if pick < 0.35:
            return 'shared Acc(9)', self.fresh
        if pick < 0.6:
            t, n = self.num()
            return f'xs[{t}]', lambda e: self.of(e['xs'], n(e))
        if pick < 0.85:
            t, n = self.place()
            return f'{t}.a', lambda e: n(e)['a']
        o = r.choice(['o', 'p'])
        return o, lambda e: e[o]

    @staticmethod
    def sends(e, *what):
        e['sent'].append(set(what))

    def send(self):
        r = self.r
        pick = r.random()
        if self.items and pick < 0.25:
            c = r.choice(self.items)
            return [f'ch.send({c})'], lambda e: self.sends(e, e[c])
        if pick < 0.5:
            t, n = self.num()
            return [r.choice(['ch.send(%s)', 'snd(ch, %s)']) % f'xs[{t}]'], lambda e: self.sends(e, self.of(e['xs'], n(e)))
        if pick < 0.65:
            t, n = self.place()
            return [f'ch.send({t}.a)'], lambda e: self.sends(e, n(e)['a'])
        if pick < 0.8:
            t, n = self.num()

            def run(e):
                x = self.of(e['ns'], n(e))
                self.sends(e, x['id'], x['a'])
            return [f'cn.send(ns[{t}])'], run
        if pick < 0.92:
            n, (t, v), (w, u), two = self.name('n'), self.obj(), self.obj(), r.random() < 0.4

            def make(e):
                a = v(e)
                if two:
                    a = u(e)
                self.sends(e, self.fresh(e), a)
            return [f'val {n} = shared Nd({t})'] + ([f'{n}.a = {w}'] if two else []) + [f'cn.send({n})'], make
        t, v = self.obj()
        d = self.name('d')
        return [f'val {d} = {t}', f'ch.send({d})'], lambda e: self.sends(e, v(e))

    def change(self):
        r = self.r
        pick = r.random()
        if self.items:
            pick = 0.55 + pick * 0.45
        (t, n), (w, v) = self.num(), self.obj()

        def on_list(do):
            def run(e):
                do(e, e['xs'])
            return run
        if pick < 0.1:
            def run(e, xs):
                x = v(e)
                self.of(xs, n(e))
                xs[n(e)] = x
            return [r.choice([f'xs.set({t}, {w})', f'xs[{t}] = {w}'])], on_list(run)
        if pick < 0.17:
            def run(e, xs):
                x, i = v(e), n(e)
                if not 0 <= i <= len(xs):
                    raise Bad
                xs.insert(i, x)
            return [f'xs.insert({t}, {w})'], on_list(run)
        if pick < 0.24:
            z = self.name('z')

            def run(e, xs):
                if not xs:
                    raise Bad
                x = xs.pop()
                xs.append(x)
                xs.append(x)
            return [f'val {z} = xs.pop()', f'xs.push({z})', f'xs.push({z})'], on_list(run)
        if pick < 0.29:
            def run(e, xs):
                self.of(xs, n(e))
                del xs[n(e)]
            return [f'xs.remove({t})'], on_list(run)
        if pick < 0.36:
            u, m = self.num()

            def run(e, xs):
                x = self.of(xs, m(e))
                self.of(xs, n(e))
                xs[n(e)] = x
            return [f'put_at(xs, {t}, {u})'], on_list(run)
        if pick < 0.43:
            return [f'grow(xs, {w})'], on_list(lambda e, xs: xs.append(v(e)))
        if pick < 0.48:
            k = r.randrange(1, 4)
            return [f'grow_new(xs, {k})'], on_list(lambda e, xs: xs.extend(self.fresh(e) for _ in range(k)))
        if pick < 0.52:
            return ['xs.clear()', f'xs.push({w})'] if w[:2] != 'xs' else ['xs = both(o)'], \
                (on_list(lambda e, xs: xs.__setitem__(slice(None), [v(e)]) if w[:2] != 'xs' else xs.__setitem__(slice(None), [e['o'], self.fresh(e), e['o']])))
        if pick < 0.55:
            z = self.name('z')
            return [f'val {z} = pick(xs, {t})', f'xs.push({z})'], on_list(lambda e, xs: xs.append(self.of(xs, n(e))))
        q, m = self.place()

        def give(e):
            x = v(e)
            m(e)['a'] = x
        if pick < 0.66:
            return [f'{q}.a = {w}'], give
        if pick < 0.79:
            # (Some of these are not run: what they may change is not known then.)
            y = self.name('y')
            how = r.choice([[f'give({q}, {y})'], [f'{q}.keep({y})'], [f'println("{{num({q}, {y})}}")'], [f'if num({q}, {y}) == 7 {{ println("x") }}'],
                                                 [f'down({q}, {y}, 2)'], [f'if true {{ defer {q}.a = {y} }}'], ['if true {', f'    val d{y} = Dd({q}, {y})', f'    println("{{d{y}.a.v}}")', '}']])
            self.unread |= any(x in line for line in how for x in ('num(', 'down(', 'Dd('))
            return [f'val {y} = {w}'] + how, give
        if pick < 0.84:
            u, k = self.place()

            def run(e):
                m(e)['a'] = k(e)['a']
            return [f'pass_on({q}, {u})'], run
        if pick < 0.9:
            def run(e):
                m(e)['a'] = self.fresh(e)
            return [f'{q}.renew(3)'], run
        if pick < 0.95:
            return ['o = other(k)'], lambda e: e.__setitem__('o', self.fresh(e))
        return ['k += 1'], lambda e: e.__setitem__('k', e['k'] + 1)

    def loop(self, depth=0):
        if self.r.random() < 0.12:
            c = self.name('c')

            def run(e):
                for x in list(e['xs']):
                    self.sends(e, x)
            return ['xs.forEach(func(%s: shared Acc) { ch.send(%s) })' % (c, c)], run
        return super().loop(depth)

    def make(self):
        r = self.r
        self.items, self.vars, self.nums = [], ['k'], ['k']
        pick = lambda: r.choice(['shared Acc(1)'] * 5 + ['o', 'p'])
        items, boxes, alias = [pick() for _ in range(r.randrange(1, 4))], [r.choice(['new'] * 4 + ['b', 'c']) for _ in range(r.randrange(1, 4))], r.choice('bc')
        inner = [pick() for _ in boxes]
        before = [self.change() for _ in range(r.choice([0, 1, 1, 2]))]
        parts = before + [self.loop()]
        if r.random() < 0.15:
            m = r.randrange(1, 4)
            parts.append(([f'each_of(ch, xs, {m})'], lambda e: [self.sends(e, self.of(e['xs'], i)) for i in range(m)]))
        lines, run = self.seq(parts)

        def whole():
            e = {'#': 2, 'o': 1, 'p': 2, 'k': 0, 'done': False, 'sent': []}
            value = lambda x: e[x] if x in ('o', 'p') else self.fresh(e)
            e['b'], e['c'] = self.new_box(e, self.fresh(e)), self.new_box(e, self.fresh(e))
            e['e'] = e[alias]
            e['xs'] = [value(x) for x in items]
            e['ns'] = [e[x] if x != 'new' else self.new_box(e, value(a)) for x, a in zip(boxes, inner)]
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
            self.twice = sum(map(len, sent)) != len(set().union(*sent))
        listed = ', '.join(x if x != 'new' else f'shared Nd({a})' for x, a in zip(boxes, inner))
        head = ['var o = shared Acc(0)', 'val p = shared Acc(0)', f'var xs: [shared Acc] = [{", ".join(items)}]', 'val b = shared Nd(shared Acc(2))',
                'val c = shared Nd(shared Acc(3))', f'val e = {alias}', f'var ns: [shared Nd] = [{listed}]', 'var k = 0', 'var done = false']
        return '\n'.join(self.ind(head + lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--seeds', default='1-600')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--over', type=int, default=-1)
    ap.add_argument('--keep')
    ap.add_argument('--against')
    ap.add_argument('-v', action='store_true')
    ap.add_argument('--more', action='store_true', help='functions, methods, every change of a list and objects that lead to others')
    a = ap.parse_args()
    first, last = map(int, a.seeds.split('-'))
    cases = [(s, c) for s in range(first, last + 1) for c in [(More if a.more else Case)(s, bool(a.against))] if c.twice is not None]
    worse = []
    with tempfile.TemporaryDirectory(prefix='sent_turns_') as tmp:
        work = a.keep or tmp
        os.makedirs(work, exist_ok=True)

        def one(at):
            part = cases[at:at + PER_FILE]
            head = HEAD.replace(INIT, INIT + METHODS) + MORE if a.more else HEAD
            text, line, where = head, head.count('\n'), []
            line0 = line
            cn, given = (', cn: shared Channel[shared Nd]', ', cn') if a.more else ('', '')
            for seed, c in part:
                t = f'func f{seed}(ch: shared Channel[shared Acc]{cn}) {{\n{c.text}\n}}\n'
                where.append((line + 1, line + t.count('\n'), seed, c))
                text += t
                line += t.count('\n')
            text += 'func work(ch: shared Channel[shared Acc]) -> Int {\n    val a = ch.recv()\n    a.v += 1\n    return a.v\n}\nfunc main() {\n    val ch = shared Channel[shared Acc](64)\n' \
                    '    val t = spawn("t") { return work(ch) }\n    val u = spawn("u") { return work(ch) }\n' + ('    val cn = shared Channel[shared Nd](64)\n    val w = spawn("w") { return cn.recv().a.v }\n' if cn else '') + ''.join(f'    f{s}(ch{given})\n' for s, _ in part) + '    println("{await t} {await u}")\n' + ('    println("{await w}")\n' if cn else '') + '}\n'
            path = os.path.join(work, f'sent_turns_{part[0][0]}.iron')
            with open(path, 'w') as f:
                f.write(text)
            hits, other = read(a.ironc, path)
            # (Another rule refuses the program: a field lent to a call that changes it.)
            where = [w for w in where if not (a.more and any(w[0] <= at <= w[1] for at, _ in other))]
            other = [t for at, t in other if not a.more or at <= line0]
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
                    other.append((int(m[3]), f'{path}: {m[1]}{m[2]}'))
            if r.returncode not in (0, 1) or (r.returncode and not hits and not other):
                other.append((0, f'{path}: exit {r.returncode}: {out[-300:]}'))
            return hits, other
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            answers = list(pool.map(one, range(0, len(cases), PER_FILE)))
    holes, over, wrong, unread, counts = [], [], [], [], {}
    for got, other in answers:
        wrong += other
        for seed, c, refused in got:
            counts[(c.twice, refused)] = counts.get((c.twice, refused), 0) + 1
            if c.twice and not refused:
                (unread if c.unread and not a.against else holes).append((seed, c))
            if refused and not c.twice:
                over.append((seed, c))
    for what, group in (('sent twice, and accepted', holes), ('correct, and refused', over), ('correct, and refused by this one alone', worse)):
        for seed, c in group[:None if a.v else 5 if what[0] == 's' else 0]:
            print(f'-- seed {seed}: {what}\n{c.text}')
    for w in wrong[:10]:
        print('-- not read:', w)
    print(f'sent_turns_fuzz: {len(cases)} programs; sent twice: {counts.get((True, True), 0)} refused, {len(holes)} accepted; '
          f'correct: {counts.get((False, False), 0)} accepted, {len(over)} refused')
    if unread:
        print(f'{len(unread)} more that send twice are accepted, with code that is not read before the send: seeds {" ".join(str(s) for s, _ in unread[:8])}')
    if a.against:
        print(f'{len(worse)} correct programs are refused and were not')
    return 1 if holes or wrong or (a.over >= 0 and len(over) > a.over) else 0


if __name__ == '__main__':
    sys.exit(main())
