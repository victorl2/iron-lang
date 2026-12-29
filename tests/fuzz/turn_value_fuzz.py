#!/usr/bin/env python3
"""What number does each turn of a parallel `for` come to (#3818)?

A build without the checker follows the first turns of such a loop with the
numbers they have, and refuses two that write one element. This writes random
functions `f(i)` that calculate with numbers, copies of objects, objects in
objects, lists, maps, closures, handles and `copy` blocks, and write the
element that the result names.

The truth is the program itself: a build that calls the functions one turn
after the other prints the number each turn came to. A function that is
refused though its turns write different elements is a failure. A race that is
left to the checked modes is counted only.

Usage: turn_value_fuzz.py IRONC WORKDIR FIRST COUNT [-jN]
"""
import concurrent.futures
import os
import random
import re
import subprocess
import sys

FUNCTIONS = 40
HEAD = '''object Page {
    var n: Int
    init() { self.n = 0 }
}
object Num {
    var n: Int
    init(n: Int) { self.n = n }
    func set(n: Int) { self.n = n }
    pure func plus(k: Int) -> Int { return self.n + k }
}
object Outer {
    var a: Num
    var k: Int
    init(n: Int) {
        self.a = Num(n)
        self.k = n
    }
}
object Renewed {
    var n: Int
    var m: Int
    var o: Num
    init(n: Int) {
        self.n = n
        self.m = 0
        self.o = Num(n)
    }
    copy { self.m = self.m + 1 }
    readonly func see(b: shared Room) -> Int {
        b.k.n += 1
        b.k.o.n = 0
        return self.n + self.o.n
    }
    func look(b: shared Room) -> Int {
        b.k.n += 1
        return self.n + self.o.n
    }
    readonly func plus(k: Int) -> Int { return self.n + self.o.n + k }
}
object Room {
    var k: Renewed
    var rows: [Renewed]
    init(n: Int) {
        self.k = Renewed(n)
        self.rows = [Renewed(n), Renewed(0)]
    }
    readonly func get() -> Renewed { return self.k }
    func zap(q: Int) -> Int {
        self.k.o.n = q
        self.rows[0].n = q
        return 0
    }
}
nocopy object Only {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func plus(k: Int) -> Int { return self.n + k }
}
object Lender {
    var one: Only
    init(n: Int) { self.one = Only(n) }
    func set(k: Int) -> Int {
        self.one.n = k
        return 0
    }
}
object Crate {
    var n: Int
    var m: Int
    var xs: [Int]
    var o: Num
    init(n: Int) {
        self.n = n
        self.m = 0
        self.xs = [0, n, 1]
        self.o = Num(n)
    }
    func bump(k: Int) -> Int {
        self.n += k
        return self.m
    }
    func turn_over() {
        val t = self.n
        self.n = self.m
        self.m = t
    }
}
enum Value {
    None,
    Number(Int),
    Held(Num),
}
func poke(h: shared Page) { h.n += 1 }
func given(k: Renewed, b: shared Room, q: Int) -> Int {
    val z = b.zap(q)
    return k.o.n + k.n
}
func lent(o: Only, k: Int) -> Int { return o.n + k }
func zero(var o: Num) -> Int {
    o.n = 0
    return 0
}
func put(var a: Int, k: Int) { a = k }
func swap(var a: Int, var b: Int) {
    val t = a
    a = b
    b = t
}
func store(b: shared Crate, k: Int) -> Int {
    b.n = k
    return b.m
}
func after(o: Num) -> Num {
    var c = o
    c.n += 1
    return c
}
func same(b: shared Crate) -> shared Crate { return b }
func either(a: shared Crate, b: shared Crate, k: Int) -> shared Crate {
    if k % 2 == 0 { return a }
    return b
}
func pair(a: Int, b: Int) -> (Int, Int) { return (b, a) }
func sum(k: Int, so_far: Int) -> Int {
    if k <= 0 { return so_far }
    return sum(k - 1, so_far + k)
}
func put_second(var xs: [Int], k: Int) { xs[1] = k }
func apply(f: func(Int) -> Int, k: Int) -> Int { return f(k) }
func num(k: Int) -> Int { return k }
'''
# What #3849 taught the pass: slices, views, the stages of a list, maps and
# sets, `is` and `match` on an interface value, `try`. Written by functions of
# their own, with random numbers of their own.
MORE_FUNCTIONS = 30
MORE_HEAD = '''
interface Kind { readonly func size() -> Int }
object Small impl Kind {
    val n: Int
    readonly func size() -> Int { return self.n }
}
object Large impl Kind {
    val n: Int
    readonly func size() -> Int { return self.n + 1 }
}
object Tiny impl Kind {
    readonly func size() -> Int { return 0 }
}
enum Bad { No(Int) }
func kind(k: Int, n: Int) -> Kind {
    if k % 3 == 0 { return Small(n) }
    if k % 3 == 1 { return Large(n) }
    return Tiny()
}
func size_of(k: Kind) -> Int {
    match k {
        Small(a) -> { return a.n }
        Large(b) -> { return b.n + 5 }
        else -> { return 9 }
    }
}
func odd(k: Int) -> Result[Int, Bad] {
    if k % 2 == 0 { return Result.Err(Bad.No(k)) }
    return Result.Ok(k + 1)
}
func both(a: Int, b: Int, var seen: Int) -> Result[Int, Bad] {
    defer seen += 1
    val x = try odd(a)
    seen += 2
    for k in range(3) {
        val y = try odd(b + k * 2)
        seen += y
    }
    return Result.Ok(x + try odd(b))
}
func number(r: Result[Int, Bad]) -> Int {
    match r {
        Result.Ok(k) -> { return k }
        Result.Err(e) -> {
            match e { Bad.No(k) -> { return k * 2 } }
        }
    }
}
func total(v: View[Int]) -> Int {
    var t = v.len()
    for x in v { t = t * 2 + x }
    return t
}
func write_at(v: ViewMut[Int], k: Int, n: Int) { v[k] = n }
func dent(var x: Num, k: Int) -> Int {
    x.n = k
    return k
}
'''
MORE_STATEMENTS = [
    'val Z = xs[0..2]\nxs[0] = S\nV = Z[0] + Z.len()', 'val Z = ys[1..]\nys[1] = S\nL = Z[S & 1]', 'xs = ys[0..3]', 'val Z = fx[0..2]\nfx[1] = S\nV = Z[1]',
    'val Z = rs[0..2]\nrs[0].o.n = S\nL = Z[0].o.n + Z[1].m', 'val Z = h.rows[0..1]\nL = Z[0].n + Z[0].m',
    'V = xs.view()[D]', 'V = xs.view().slice(1, 3)[S & 1]', 'V = ys.view().slice(0, 3).slice(1, 3).len()',
    'V = total(xs)', 'V = total(ys.view().slice(D, 3))', 'V = total(gx.view())', 'write_at(xs.view_mut(), D, S)', 'write_at(ys.view_mut(), D, S)',
    'write_at(xs.view_mut().slice(1, 3), S & 1, S)', 'write_at(fx.view_mut(), S & 1, S)', 'xs.view_mut().slice(0, 2).fill(S)',
    'ys.view_mut().copy_from(xs.view().slice(1, 3))', 'xs.view_mut().slice(1, 3).copy_from(xs.view().slice(0, 2))',
    'val Z = ys.view().index_of(S)\nif Z != null { L = Z }', 'xs = ys.view().slice(0, 3).to_list()',
    'for Z in xs.view() {\n    V += Z\n}', 'for Z in ys.view().slice(1, 3) {\n    V = V * 2 + Z\n}', 'for Z in fx.view() {\n    V += Z\n}',
    'for Z in fo.view() {\n    V += Z.a.n\n}', 'for Z in s.xs[0..2] {\n    V += Z\n}',
    'for Z in rs.view() {\n    V += Z.n + Z.m\n}',
    'xs.forEach(func(Z: Int) { V = V * 2 + Z })', 'xs.forEach(func(Z: Int) { s.n += Z })', 'gx.forEach(func(Z: Int) { V += Z })',
    'xs = ys.map(func(Z: Int) -> Int { return Z + S })', 'V = ys.map(num)[D]', 'fo.forEach(func(Z: Outer) {\n    fo[1].k = S\n    V += Z.k\n})',
    'val Z = rs.map(func(q: Renewed) -> Int { return q.n + q.m })\nV = Z[S & 1]', 'val Z = xs.map(func(q: Int) -> Num { return Num(q) })\nL = Z[D].n',
    'val Z = ys.filter(func(q: Int) -> Bool { return q > S })\nV = Z.len()\nif Z.len() > 1 { L = Z[1] }',
    'val Z = rs.filter(func(q: Renewed) -> Bool { return q.n > S })\nif Z.len() > 0 { L = Z[0].n + Z[0].m }',
    'V = ys.reduce(S, func(q: Int, Zb: Int) -> Int { return q * 2 + Zb })',
    'V = xs.map(func(q: Int) -> Int { return q + 1 }).filter(func(q: Int) -> Bool { return q > 1 }).sum()',
    'val Z = [Num(S), Num(S)]\nval Zb = Z.reduce(Num(S), func(q: Num, p: Num) -> Num { return Num(q.n + p.n) })\nL = Zb.n', 'V = xs.sum()',
    'if ys.contains(S) { L = S }',
    'var Z: Map[Int, Int] = Map()\nZ.put(1, S)\nZ.put(S, S)\nval Zb = Z.remove(S)\nL = Z.len()\nif Zb and not Z.has(1) { V = S }\nV += Z.get_or(1, S)',
    'var Z: Map[Int, Int] = Map()\nZ.put(S, S)\nfor Zb in Z.keys() { V += Zb }\nfor Zc in Z.values() { V = V * 2 + Zc }',
    'var Z: Map[Int, Int] = Map()\nZ.put(S, S)\nfor (Zb, Zc) in Z { V = Zb * 2 + Zc }\nval Zd = Z.copy()\nZ.put(1, S)\nZ.remove(S)\nV += Zd.len() * 2 + Z.len()\nif Zd.has(1) { L = S }',
    'var Z: Map[String, Num] = Map()\nZ.put("a", o)\no.n = S\nZ.put("b", p)\nZ.remove("a")\nif not Z.has("a") { L = Z.get("b").n }\nZ.clear()\nV = Z.len()',
    'var Z: Set[Int] = Set()\nif Z.add(S) { V = S }\nif Z.add(S) { L = S }\nZ.remove(S)\nV += Z.len()\nif Z.has(S) { V += 1 }',
    'var Z: Set[Int] = Set()\nZ.add(S)\nfor Zb in Z { V += Zb }\nval Zc = Z.values()\nL = Zc[0]',
    'val Z = kind(S, S)\nif Z is Small { V = Z.n } elif Z is Large { L = Z.n }', 'V = size_of(kind(S, S))',
    'var Z = kind(S, S)\nmatch Z {\n    Small(Zb) -> {\n        L = Zb.n\n        Z = kind(1, S)\n    }\n    Large -> { L = S }\n    else -> { Z = kind(0, S) }\n}\nV = Z.size()',
    'val Z = [kind(0, S), kind(S, S), kind(1, S)]\nfor Zb in Z {\n    if not (Zb is Tiny) { V = V * 2 + Zb.size() }\n}\nif Z[1] is Tiny { L = S }',
    'var Z = [S, S]\nval Zb = Z.take()\nZ.push(S)\nL = Zb[S & 1] + Z[0] + Z.len()', 'var Z = xs.copy()\nval Zb = Z.take()\nxs[0] = S\nV = Zb[D] + Z.len()',
    'var Z: Map[Int, Num] = Map()\nZ.put(1, o)\no.n = S\nval Zb = Z.take()\nZ.put(2, p)\nL = Zb.get(1).n + Z.len()\nif Z.has(1) { V = S }',
    'V = number(both(S, S, a))', 'L = number(odd(S))', 'val Z = both(S, S, b)\nif Z.is_ok() { L = S }',
]
LOCALS = '''    var a = 0|i
    var b = i
    var c = 0|i|1
    var o = Num(0|i)
    var p = Num(i)
    var s = shared Crate(0|i)
    var t = shared Crate(i)
    var xs = [i, 0, 1]
    var ys = [0, i, 2]
    var fx: [Int; 2] = [i, 0]
    var gx: [Int; 2] = [0, i]
    var h = shared Room(0|i)
    var u = Renewed(i)
    var v = Renewed(0)
    var rs = [Renewed(i), Renewed(0)]
    var ob = Outer(i)
    var oc = Outer(0|i)
    var fo: [Outer; 2] = [Outer(0), Outer(i)]
    val w = shared Lender(0|i)'''

# L: a place that holds a number; V: a local number; E, S: an expression, a
# short one; C: a condition; Z: a new name; B: a block; D: a digit below 3.
PLACES = ['a', 'b', 'c', 'o.n', 'p.n', 's.n', 't.n', 's.m', 't.m', 's.o.n', 't.o.n', 's.xs[1]', 't.xs[D]', 'xs[D]', 'ys[D]',
          'fx[0]', 'fx[1]', 'h.k.n', 'h.k.m', 'h.k.o.n', 'u.n', 'u.m', 'u.o.n', 'v.o.n', 'v.n', 'h.rows[0].n',
          'h.rows[1].o.n', 'rs[0].n', 'rs[1].o.n', 'ob.a.n', 'oc.a.n', 'ob.k', 'fo[0].a.n', 'fo[1].k', 'w.one.n']
EXPRESSIONS = ['(S + S)', '(S - S)', '(S * S)', '(S ^ S)', '(S & 3)', '(S >> 1)', 'max(S, S)', 'min(S, S)', 's.bump(S)',
               'store(t, S)', 'sum(S & 3, S)', 'apply(num, S)', 'apply(func(q: Int) -> Int { return q + 1 }, S)',
               'after(o).n', 'either(s, t, S & 1).n', '(S & 7) % 3', '(S & 7) / 2', 'S % 3', 'S / 2', 'xs[S & 1]', 'p.plus(zero(p))',
               'h.k.see(h)', 'h.k.look(h)', 'h.k.plus(h.zap(S))', 'h.rows[0].see(h)', 'u.see(h)', 'given(h.k, h, S)',
               'given(h.rows[0], h, S)', 'given(u, h, 1)', 'lent(w.one, w.set(S))', 'w.one.plus(w.set(S))', 'Int(Int32(S & 9) % 4)']
STATEMENTS = ['L = E', 'L = E', 'L = E', 'L += E', 'L -= S', 'L ^= S', 'put(L, E)',
              'val Z = o\no.n = S\nV = Z.n', 'val Z = p\np.n = S\nV = Z.n',
              'val Z = xs.copy()\nxs[0] = S\nV = Z[0]', 'val Z = ys.copy()\nys[1] = S\nV = Z[1]',
              'var Z = V\nval Zf = func(q: Int) -> Int {\n    Z += q\n    return Z\n}\nL = Zf(S)\nZ += 1\nV = Z + Zf(1)',
              'val (Z, Zb) = pair(S, S)\nL = Z\nL = Zb',
              'match S & 3 {\n    0 -> { L = S }\n    1 -> { L = S }\n    else -> { L = S }\n}',
              'for Z in ys {\n    V += Z\n}', 'for Z in s.xs {\n    V += Z\n}', 'for Z in fx {\n    V += Z\n}',
              'val Z = Value.Number(S)\nmatch Z {\n    Value.Number(Zq) -> { L = Zq }\n    else -> {}\n}',
              'val Z = Value.Held(ob.a)\nL = S\nmatch Z {\n    Value.Held(Zq) -> { L = Zq.n }\n    else -> {}\n}',
              'val Z = Value.Held(u.o)\nu.o.n = S\nmatch Z {\n    Value.Held(Zq) -> { L = Zq.n }\n    else -> {}\n}',
              'var Z = [S]\nZ.push(S)\nL = Z[Z.len() - 1]',
              'var Z: Map[Int, Int] = Map()\nZ.put(1, S)\nZ.put(2, S)\nZ.put(1, S)\nL = Z.get(2)',
              'val Z = fx\nfx[0] = S\nV = Z[0] + gx[0]',
              'for Z in rs {\n    rs[0].o.n = S\n    rs[1].n += 1\n    V += Z.o.n\n    V += Z.n\n}',
              'for Z in h.rows {\n    h.rows[0].o.n = S\n    val Zc = Z\n    L = Zc.o.n\n}',
              'for Z in fo {\n    fo[0].a.n = S\n    fo[1].k += 1\n    V += Z.a.n + Z.k\n}',
              'val Z = u\nval Zf = func() -> Int { return Z.o.n + Z.m }\nu.o.n = S\nL = Zf()',
              'val Z = h.k\nval Zf = func() -> Int { return Z.o.n + Z.m }\nh.k.o.n = S\nL = Zf()']
STATEMENTS += ['o = p', 'p = o', 's = t', 't = same(s)', 's = shared Crate(S)', 't = either(s, t, i)', 'o = after(p)', 'fx = [i, 1]',
               'gx = fx', 's.turn_over()', 't.turn_over()', 'put_second(xs, S)', 'put_second(s.xs, S)', 'swap(a, b)', 'o.set(S)',
               'u = v', 'v = u', 'h.k = u', 'u = h.k', 'v = h.get()', 'h.rows[0] = u', 'u = h.rows[0]', 'rs[1] = v', 'v = rs[0]',
               'ob = oc', 'oc = ob', 'ob.a = oc.a', 'fo[0] = ob', 'oc = fo[1]', 'ob = Outer(S)', 'u = Renewed(S)', 'ob.a = o',
               'o = oc.a', 'rs = h.rows.copy()', 'h.rows = rs.copy()', 'fo = [ob, oc]']
BLOCKS = ['if C {\nB\n} else {\nB\n}', 'if C {\nB\n}', 'for Z in range(2) {\n    L += Z\nB\n}', 'for Z in range(i + 1) {\n    L += Z\nB\n}']
RESULTS = ['a', 'b', 'i', 'i + b', 'a + b', 'o.n', 's.n', 't.xs[1]', 'xs[0]', 'h.k.o.n', 'u.n', 'u.m + i', 'v.o.n', 'rs[0].n',
           'ob.a.n', 'oc.a.n', 'h.rows[0].o.n', 'fo[0].a.n', 'w.one.n']


class Writer:
    def __init__(self, r, statements=STATEMENTS):
        self.r, self.names, self.statements = r, 0, statements

    def fill(self, text, depth, looped):
        """The text with its capitals replaced: each by something new, `Z` by one name."""
        self.names += 1
        name = f'z{self.names}'

        def one(m):
            c = m.group(0)
            if c == 'Z':
                return name
            if c == 'B':
                return self.block(depth - 1, looped or text.startswith('for'))
            if c == 'V':
                return self.r.choice('abc')
            if c == 'D':
                return self.r.choice('012')
            if c == 'L':
                return self.fill(self.r.choice(PLACES), depth, looped)
            if c == 'C':
                x = f'{self.short()} {self.r.choice(["<", "==", "!=", ">", ">=", "<="])} {self.short()}'
                if self.r.random() < 0.3:
                    x = f'({x}) {self.r.choice(["and", "or"])} ({self.short()} < {self.short()})'
                return f'not ({x})' if self.r.random() < 0.1 else x
            if c == 'E':
                return self.fill(self.r.choice(EXPRESSIONS), depth, looped) if self.r.random() < 0.5 else self.short()
            return self.short()
        return re.sub(r'(?<![A-Za-z0-9_])[LVESCBD](?![A-Za-z0-9_])|(?<![A-Za-z0-9_])Z(?=[a-z]?(?![A-Za-z0-9_]))', one, text)

    def short(self):
        x = self.r.random()
        return 'i' if x < 0.4 else str(self.r.randrange(4)) if x < 0.55 else self.fill('L', 0, False)

    def block(self, depth, looped):
        out = []
        for _ in range(self.r.randrange(1, 4)):
            x = self.r.random()
            if depth > 0 and x < 0.2:
                text = self.fill(self.r.choice(BLOCKS), depth, looped)
            elif looped and x < 0.27:
                text = self.fill('if C { %s }' % self.r.choice(['break', 'continue']), depth, looped)
            else:
                text = self.fill(self.r.choice(self.statements), depth, looped)
            out += ['    ' + line for line in text.split('\n')]
        return '\n'.join(out)

    def text(self, k):
        starts = re.sub(r'\d(\|\w)+', lambda m: self.r.choice(m.group(0).split('|')), LOCALS)
        return (f'val pages{k}: [shared Page] = [{", ".join(["shared Page()"] * 8)}]\nfunc f{k}(i: Int) {{\n{starts}\n' +
                self.block(2, False) + '\n' + self.block(2, False) +
                f'\n    val at = {self.r.choice(RESULTS)}\n    SAY\n    if at >= 0 and at < 8 {{ poke(pages{k}[at]) }}\n}}\n')


def run(args):
    p = subprocess.run(args, capture_output=True, text=True, errors='replace', timeout=300)
    return p.returncode, p.stdout + p.stderr


def one(ironc, work, seed):
    r = random.Random(seed * 7919 + 3818)
    functions = [Writer(r).text(k) for k in range(FUNCTIONS)]
    more = random.Random(seed * 7919 + 3849)
    functions += [Writer(more, STATEMENTS + 2 * MORE_STATEMENTS).text(FUNCTIONS + k) for k in range(MORE_FUNCTIONS)]
    count = len(functions)
    beside, after = os.path.join(work, f'beside{seed}.iron'), os.path.join(work, f'after{seed}.iron')
    with open(beside, 'w', encoding='utf-8') as f:
        f.write(HEAD + MORE_HEAD + ''.join(functions).replace('    SAY\n', '') + 'func main() {\n' +
                ''.join(f'    for i in range(4) parallel {{ f{k}(i) }}\n' for k in range(count)) + '}\n')
    with open(after, 'w', encoding='utf-8') as f:
        f.write(HEAD + MORE_HEAD + ''.join(functions).replace('SAY', 'println("w {at}")') + 'func main() {\n' +
                ''.join(f'    for i in range(4) {{\n        println("t {k}")\n        f{k}(i)\n    }}\n'
                        for k in range(count)) + '}\n')
    code, out = run([ironc, 'check', '--no-borrow-cache', '--borrow-check=off', beside])
    errors = [x for x in out.split('\n') if x.startswith('error')]
    refused = {int(k) for k in re.findall(r'calls `f(\d+)`, which writes', out)}
    if len(errors) != len(refused) or (code != 0) != bool(refused):
        return [f'seed {seed}: the check says something else: {(errors or [out])[0][:300]}'], (0, 0, 0)
    exe = after[:-5]
    code, out = run([ironc, 'build', '--borrow-check=off', after, '-o', exe])
    if code:
        return [f'seed {seed}: not built: {out[max(out.find("error"), 0):][:300]}'], (0, 0, 0)
    code, out = run([exe])
    os.remove(exe)
    if code:
        return [f'seed {seed}: the program failed: {out[-300:]}'], (0, 0, 0)
    came_to, exact, k = {}, {}, None
    for word in (line.split() for line in out.split('\n')):
        if word and word[0] == 't':
            k = int(word[1])
        elif word:
            exact.setdefault(k, []).append(int(word[1]))
            if 0 <= int(word[1]) < 8:
                came_to.setdefault(k, []).append(int(word[1]))
    race = {k for k, at in came_to.items() if len(set(at)) < len(at)}
    bad = [f'seed {seed}: refused, and no two turns write one element:\n{functions[k]}' for k in sorted(refused - race)]
    # The same functions, where each turn writes an element of its own if it
    # comes to the number that it came to, and the element of another turn if
    # not. So one number that is followed wrongly is a refusal.
    for k, at in exact.items():
        other = ' and '.join(f'not (i == {i} and at == {n if n > -2 ** 63 else f"({n + 1} - 1)"})' for i, n in enumerate(at))
        functions[k] = re.sub(r'    SAY\n    if at >= 0.*\n', lambda _: f'    var to = i\n    if {other} {{ to = (i + 1) % 4 }}\n    poke(pages{k}[to])\n',
                              functions[k])
    with open(beside, 'w', encoding='utf-8') as f:
        f.write(HEAD + MORE_HEAD + ''.join(functions) + 'func main() {\n' +
                ''.join(f'    for i in range(4) parallel {{ f{k}(i) }}\n' for k in range(count)) + '}\n')
    code, out = run([ironc, 'check', '--no-borrow-cache', '--borrow-check=off', beside])
    wrong = {int(k) for k in re.findall(r'calls `f(\d+)`, which writes', out)}
    if code and not wrong:
        bad.append(f'seed {seed}: the exact program does not check: {out[:300]}')
    bad += [f'seed {seed}: a turn is followed to another number than it comes to:\n{functions[k]}' for k in sorted(wrong)]
    return bad, (len(refused & race), len(race - refused), count - len(refused | race))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('-j')]
    jobs = next((int(a[2:]) for a in sys.argv[1:] if a.startswith('-j')), 4)
    ironc, work, first, count = os.path.abspath(args[0]), args[1], int(args[2]), int(args[3])
    os.makedirs(work, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
        done = list(pool.map(lambda s: one(ironc, work, s), range(first, first + count)))
    bad = [x for b, _ in done for x in b]
    refused, left, own = (sum(n[k] for _, n in done) for k in range(3))
    print('\n'.join(bad[:20]))
    print(f'one element for two turns: {refused} refused, {left} left to the checked modes; '
          f'{own} with elements of their own accepted')
    if bad or not refused or not own:
        print(f'turn_value_fuzz: {len(bad)} wrong')
        return 1
    print('turn_value_fuzz OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
