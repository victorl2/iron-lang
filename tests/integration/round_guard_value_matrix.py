#!/usr/bin/env python3
"""The guard of a `for` round goes by what is in the element (#2659).

A round guards the objects with a `drop` block in its element: replacing one
under the round stops the program. Only those that were in the element when
the round (for a loop over an array: the loop) began are read by it. An
optional that is null, an enum in its empty variant and an implementor
without such an object hold none, and what is stored there later is not one.

Two programs are built for every element shape (SHAPES), one with the loops
over a view and one with all others (LOOPS). A program reads which loop to
run and a script of changes from its input, and is run with many scripts.
The model below keeps which object is where, which ones an unfinished round
reads, and says of each run:

  false stop   the program stopped at a change that releases and moves no
               object an unfinished round reads
  missed stop  such an object was released where the loop does not hold the
               place, and the program went on
  stale read   an object was read after its `drop` block ran
  other value  a round read another value than its variable was given
  lost         an object was not dropped exactly once by the end

A stop of another rule is not judged: a place the loop holds may not give its
value away, whatever it is (`take()`, `pop()`, `remove()`), a `nocopy` object
a round reads may not be changed where it is, and a view pins what it reads.

  round_guard_value_matrix.py IRONC WORKDIR [-j N] [--scripts N] [--only S]
                              [--seed N] [--valgrind] [--expect-false-stops]

--expect-false-stops is for a compiler from before the change: false stops
are counted and are not failures.
"""
import argparse
import collections
import concurrent.futures as cf
import os
import random
import subprocess
import sys

COMMON = '''import io
var made = 0
nocopy object Res {
    var id: Int
    var label: String
    init() {
        made = made + 1
        self.id = made
        self.label = "L{made} padded so that it lies on the heap"
    }
    drop { println("drop {self.id}") }
}
func text(r: Res) -> String { return "{r.id}:{r.label.len()}" }
func opt(b: Int) -> Res? {
    if b == 1 { return Res() }
    return null
}
func r_opt(o: Res?) -> String {
    if o != null { return text(o) }
    return "-"
}
enum Item { Empty, One(Res), Num(Int) }
func item(b: Int) -> Item {
    if b == 1 { return Item.One(Res()) }
    if b == 2 { return Item.Num(7) }
    return Item.Empty
}
func r_item(it: Item) -> String {
    match it {
        Item.One(r) -> { return text(r) }
        Item.Num(n) -> { return "-" }
        Item.Empty -> { return "-" }
    }
}
func opt_item(b: Int) -> Item? {
    if b == 0 { return null }
    if b == 1 { return Item.One(Res()) }
    return Item.Empty
}
func r_opt_item(o: Item?) -> String {
    if o != null { return r_item(o) }
    return "-"
}
enum Tree { Leaf, One(Res), Node(Int, Tree) }
func tree(b: Int) -> Tree {
    if b == 1 { return Tree.Node(1, Tree.One(Res())) }
    if b == 2 { return Tree.Node(2, Tree.Leaf) }
    if b == 3 { return Tree.One(Res()) }
    return Tree.Leaf
}
func r_tree(t: Tree) -> String {
    match t {
        Tree.Leaf -> { return "-" }
        Tree.One(r) -> { return text(r) }
        Tree.Node(n, sub) -> { return r_tree(sub) }
    }
}
interface Shape {
    readonly func show() -> String
    func renew(b: Int)
}
object Plain impl Shape {
    var n: String
    init() { self.n = "plain and long enough to lie on the heap" }
    readonly func show() -> String { return "-" }
    func renew(b: Int) { self.n = "plain again, long enough to lie on the heap" }
}
object Small impl Shape {
    var tok: Res?
    init(b: Int) { self.tok = opt(b) }
    readonly func show() -> String {
        if self.tok != null { return "{self.tok.id}:{self.tok.label.len()}" }
        return "-"
    }
    func renew(b: Int) { self.tok = opt(b) }
}
interface Wide {
    readonly func show() -> String
    func renew(b: Int)
}
object Flat impl Wide {
    var n: String
    init() { self.n = "flat and long enough to lie on the heap" }
    readonly func show() -> String { return "-" }
    func renew(b: Int) { self.n = "flat again, long enough to lie on the heap" }
}
object Large impl Wide {
    var p0: Int
    var p1: Int
    var p2: Int
    var p3: Int
    var p4: Int
    var p5: Int
    var p6: Int
    var p7: Int
    var p8: Int
    var p9: Int
    var p10: Int
    var p11: Int
    var p12: Int
    var p13: Int
    var p14: Int
    var p15: Int
    var p16: Int
    var p17: Int
    var p18: Int
    var p19: Int
    var p20: Int
    var p21: Int
    var p22: Int
    var p23: Int
    var tok: Res?
    init(b: Int) {
        self.p0 = 0
        self.p1 = 1
        self.p2 = 2
        self.p3 = 3
        self.p4 = 4
        self.p5 = 5
        self.p6 = 6
        self.p7 = 7
        self.p8 = 8
        self.p9 = 9
        self.p10 = 10
        self.p11 = 11
        self.p12 = 12
        self.p13 = 13
        self.p14 = 14
        self.p15 = 15
        self.p16 = 16
        self.p17 = 17
        self.p18 = 18
        self.p19 = 19
        self.p20 = 20
        self.p21 = 21
        self.p22 = 22
        self.p23 = 23
        self.tok = opt(b)
    }
    readonly func show() -> String {
        if self.tok != null { return "{self.tok.id}:{self.tok.label.len()}" }
        return "-"
    }
    func renew(b: Int) { self.tok = opt(b) }
}
func shape(b: Int) -> Shape {
    if b == 0 { return Plain() }
    return Small(b)
}
func wide(b: Int) -> Wide {
    if b == 0 { return Flat() }
    return Large(b)
}
func eat_res(o: Res?) { println("eaten") }
func eat_item(o: Item?) { println("eaten") }
func eat_shape(s: Shape) { println("eaten") }
func eat_it(o: Item) { println("eaten") }
var input: [Int] = []
var at = 0
func next() -> Int {
    at = at + 1
    return input[at - 1]
}
'''


class Shape:
    """`kinds` is the kind of each slot; `fixed` where no slot comes or goes.
    `held`: a loop over the list or the array holds the place of the slots.
    `own`: the element has a `drop` block. `whole`: the element is the slot."""

    def __init__(self, kinds, decl, elem, make, read, held=False, own=False, vec=None, take=True,
                 renew=False, whole=False):
        self.kinds, self.decl, self.elem, self.make, self.read = kinds, decl, elem, make, read
        self.held, self.own, self.vec, self.take = held, own, vec, take
        self.renew, self.whole = renew, whole


MAKE = {'opt': 'opt(%s)', 'item': 'item(%s)', 'optitem': 'opt_item(%s)', 'shape': 'shape(%s)', 'wide': 'wide(%s)',
        'tree': 'tree(%s)'}
TYPE = {'opt': 'Res?', 'item': 'Item', 'optitem': 'Item?', 'shape': 'Shape', 'wide': 'Wide',
        'tree': 'Tree'}
READ = {'opt': 'r_opt(%s)', 'item': 'r_item(%s)', 'optitem': 'r_opt_item(%s)', 'shape': '%s.show()', 'wide': '%s.show()',
        'tree': 'r_tree(%s)'}
EAT = {'shape': 'eat_shape(%s)', 'opt': 'eat_res(%s)', 'optitem': 'eat_item(%s)', 'item': 'eat_it(%s)'}


def fields(kinds, before='', drop=''):
    n = range(len(kinds))
    decl = 'object E {\n' + before
    decl += ''.join('    var f%d: %s\n' % (i, TYPE[kinds[i]]) for i in n)
    decl += '    init(%s) {\n' % ', '.join('b%d: Int' % i for i in n)
    decl += ''.join('        self.f%d = %s\n' % (i, MAKE[kinds[i]] % ('b%d' % i)) for i in n)
    decl += '    }\n' + drop + '}\n'
    return decl


def reads(kinds):
    return 'return "' + ' '.join('{%s}' % (READ[k] % ('x.f%d' % i)) for i, k in enumerate(kinds)) + '"'


def record(kinds, **how):
    return Shape(kinds, fields(kinds, drop=how.pop('drop', '')), 'E',
                 'E(%s)' % ', '.join('b%d' % i for i in range(len(kinds))), reads(kinds), **how)


def vector(kind, fixed, **how):
    typ = '[%s; %s3]' % (TYPE[kind], '' if fixed else '<= ')
    decl = 'object E {\n    var v: %s\n    var n: Int\n' % typ
    decl += '    init(b0: Int, b1: Int) {\n'
    if fixed:
        decl += '        self.v = [%s, %s, %s]\n' % tuple(MAKE[kind] % b for b in ('b0', 'b1', '0'))
    else:
        decl += '        self.v = [%s, %s]\n' % tuple(MAKE[kind] % b for b in ('b0', 'b1'))
    decl += '        self.n = 1\n    }\n}\n'
    read = ('var s = ""\n    for i in range(x.v.len()) { s = "{s} {%s}" }\n    return s' % (READ[kind] % 'x.v[i]'))
    return Shape([kind] * (3 if fixed else 2), decl, 'E', 'E(b0, b1)', read,
                 vec='fixed' if fixed else 'bounded', **how)


OWN = '    drop { println("end of an E") }\n'
NEST = fields(['opt', 'item']).replace('object E', 'object In')
SHAPES = {
    'opt': record(['opt']),
    'two': record(['opt', 'opt']),
    'item': record(['item'], held=True),
    'optitem': record(['optitem'], held=True),
    'shape': record(['shape'], held=True, take=False, renew=True),
    'wide': record(['wide'], held=True, take=False, renew=True),
    'tree': record(['tree', 'opt'], held=True, take=False),
    'mixed': record(['opt', 'item', 'shape'], take=False),
    'own': record(['opt', 'item'], own=True, take=False, drop=OWN),
    'ownitem': record(['item'], own=True, take=False, drop=OWN),
    'ownopt': record(['opt'], own=True, take=False, drop=OWN),
    'bounded_opt': vector('opt', False),
    'bounded_item': vector('item', False, held=True),
    'bounded_shape': vector('shape', False, held=True),
    'fixed_opt': vector('opt', True),
    'fixed_item': vector('item', True),
    'nested': Shape(['opt', 'item'], NEST + 'object E {\n    var a: In\n    var n: Int\n'
                    '    init(b0: Int, b1: Int) {\n        self.a = In(b0, b1)\n        self.n = 1\n    }\n}\n',
                    'E', 'E(b0, b1)', 'return "{r_opt(x.a.f0)} {r_item(x.a.f1)}"', take=False),
    'bare_opt': Shape(['opt'], '', 'Res?', 'opt(b0)', 'return r_opt(x)', whole=True),
    'bare_item': Shape(['item'], '', 'Item', 'item(b0)', 'return r_item(x)', held=True, whole=True),
    'bare_wide': Shape(['wide'], '', 'Wide', 'wide(b0)', 'return x.show()', held=True, whole=True),
}
LOOPS = ('list', 'view', 'fixed', 'bounded', 'soa', 'inner')
ROWS = 3


MODES = ('after', 'around', 'under')


def scans(shape, loop):
    """The place an index names, the function that makes a change, the three
    loops and the start of one kind of loop."""
    s = SHAPES[shape]
    n = len(s.kinds) if s.vec != 'fixed' else 2
    zeros = ', '.join(['0'] * n)
    empty = '[make(%s), make(%s), make(%s)]' % (zeros, zeros, zeros)
    typ = {'list': '[%s]', 'view': '[%s]', 'fixed': '[%s; 3]', 'bounded': '[%s; <= 3]',
           'soa': '[%s, layout: soa]', 'inner': '[%s; 3]'}[loop] % s.elem
    t = ''
    if loop == 'inner':
        t += 'object Out {\n    var rows: %s\n    init() { self.rows = %s }\n}\nvar outs: [Out] = []\n' % (typ, empty)
        rows = 'outs[0].rows'
    else:
        rows = 'rows_' + loop
        t += 'var %s: %s = %s\n' % (rows, typ, empty if loop == 'fixed' else '[]')
    place = rows + '[i]'
    t += 'func change_%s(r: Int) {\n    var k = 0\n    while true {\n        val op = next()\n' % loop
    t += '        if op == 0 { return }\n        println("op")\n        val i = next()\n'
    t += '        val j = next()\n        val b = next()\n'
    t += '        if op == 1 { %s = made_next() }\n' % place

    def slot(j):
        return place if s.whole else place + ('.v[j]' if s.vec else '.a.f%d' % j if shape == 'nested' else '.f%d' % j)
    for j in [0] if s.vec else range(len(s.kinds)):
        cond = '' if s.vec else ' and j == %d' % j
        k = s.kinds[j]
        if not s.whole:
            t += '        if op == 2%s { %s = %s }\n' % (cond, slot(j), MAKE[k] % 'b')
        if s.renew:
            t += '        if op == 3%s { %s.renew(b) }\n' % (cond, slot(j))
        if k in ('opt', 'optitem') and s.take:
            t += '        if op == 4%s { %s }\n' % (cond, EAT[k] % (slot(j) + '.take()'))
    if s.vec == 'bounded':
        k = s.kinds[0]
        t += '        if op == 5 { %s.v.push(%s) }\n' % (place, MAKE[k] % 'b')
        t += '        if op == 6 { %s }\n' % (EAT[k] % (place + '.v.pop()'))
        t += '        if op == 7 { %s.v.insert(j, %s) }\n' % (place, MAKE[k] % 'b')
        t += '        if op == 8 { %s }\n' % (EAT[k] % (place + '.v.remove(j)'))
        t += '        if op == 9 { %s.v.reverse() }\n' % place
        t += '        if op == 10 { %s.v.clear() }\n' % place
    t += '    }\n}\n'
    body = {'after': '        hook(i)\n        println("read {i} {show(x)}")\n',
            'around': '        println("read {i} {show(x)}")\n        hook(i)\n        println("read {i} {show(x)}")\n',
            'under': '        println("read {i} {under(x, i)}")\n'}
    for mode in MODES:
        t += 'func %s_%s(%s) {\n    var i = 0\n    for x in %s {\n%s        i = i + 1\n    }\n}\n' % (
            loop, mode, 'v: View[%s]' % s.elem if loop == 'view' else '', 'v' if loop == 'view' else rows, body[mode])
    t += 'func main_%s(mode: Int) {\n' % loop
    if loop == 'inner':
        t += '    outs.push(Out())\n'
    for i in range(ROWS):
        t += '    %s\n' % ('%s[%d] = made_next()' % (rows, i) if loop in ('fixed', 'inner')
                           else '%s.push(made_next())' % rows)
    t += '    hook = change_%s\n' % loop
    for m, mode in enumerate(MODES):
        t += '    if mode == %d { %s_%s(%s) }\n' % (m, loop, mode, rows + '.view()' if loop == 'view' else '')
    return t + '}\n'


def program(shape, loops):
    s = SHAPES[shape]
    n = len(s.kinds) if s.vec != 'fixed' else 2
    t = COMMON + s.decl
    t += 'func make(%s) -> %s { return %s }\n' % (', '.join('b%d: Int' % i for i in range(n)), s.elem, s.make)
    t += 'func made_next() -> %s {\n%s    return make(%s)\n}\n' % (
        s.elem, ''.join('    val q%d = next()\n' % i for i in range(n)), ', '.join('q%d' % i for i in range(n)))
    t += 'func show(x: %s) -> String {\n    %s\n}\n' % (s.elem, s.read)
    t += 'var hook: func(Int) -> Void = func(i: Int) {}\n'
    t += 'func under(x: %s, i: Int) -> String {\n    hook(i)\n    return show(x)\n}\n' % s.elem
    t += ''.join(scans(shape, loop) for loop in loops)
    t += '''func main() {
    while true {
        val line = IO.read_line()
        if line == null { break }
        input.push(line.to_int_or(0))
    }
    val loop = next()
    val mode = next()
'''
    for i, loop in enumerate(loops):
        t += '    if loop == %d { main_%s(mode) }\n' % (i, loop)
    return t + '    println("end")\n}\n'


class Model:
    """Which object is where. An element is [slots, pseudo]: `pseudo` stands
    for the element itself where it has a `drop` block."""

    def __init__(self, shape, loop):
        self.s, self.loop, self.n, self.ends = SHAPES[shape], loop, 0, 0
        self.boxed = set()    # objects behind a cell of a recursive enum, which a round keeps

    def new(self, b, kind=None):
        if b == 1 or b == 3:
            self.n += 1
            if b == 1 and kind == 'tree':
                self.boxed.add(self.n)
            return self.n
        return None

    def element(self, bits):
        slots = [(self.new(b, k), b) for b, k in zip(bits, self.s.kinds)]
        if self.s.vec == 'fixed':
            slots.append((None, 0))
        self.ends += 1
        return [slots, 'E%d' % self.ends if self.s.own else None]

    @staticmethod
    def objects(e):
        return {o for o, _ in e[0] if o} | ({e[1]} if e[1] else set())

    def apply(self, rows, op):
        """Makes the change; gives (released objects, moved-out objects)."""
        k, i, j, b = op[:4]
        e = rows[i]
        if k == 1:
            new = self.element(op[4:])
            rows[i] = new
            return self.objects(e), set()
        slots = e[0]
        if k == 2:
            was = slots[j]
            slots[j] = (self.new(b, self.s.kinds[0 if self.s.vec else j]), b)
            return {was[0]} - {None}, set()
        if k == 3:
            was = slots[j]
            if was[1] == 0:
                return set(), set()
            slots[j] = (self.new(b), b if b else 2)
            return {was[0]} - {None}, set()
        if k == 4:
            was = slots[j]
            slots[j] = (None, 0)
            return set(), {was[0]} - {None}
        if k == 5:
            slots.append((self.new(b), b))
        if k == 6:
            return set(), {slots.pop()[0]} - {None}
        if k == 7:
            slots.insert(j, (self.new(b), b))
        if k == 8:
            return set(), {slots.pop(j)[0]} - {None}
        if k == 9:
            slots.reverse()
        if k == 10:
            gone = {o for o, _ in slots if o}
            slots.clear()
            return gone, set()
        return set(), set()


def script(rng, shape, loop):
    s = SHAPES[shape]
    n = 2 if s.vec == 'fixed' else len(s.kinds)
    top = {'opt': 2, 'item': 3, 'optitem': 3, 'shape': 3, 'wide': 3, 'tree': 4}

    def bits():
        # mostly empty: those are the values the guard used to stop for
        return [rng.choice([0, 0, 1, rng.randrange(top[s.kinds[q]])]) for q in range(n)]
    first = [bits() for _ in range(ROWS)]
    m = Model(shape, loop)
    rows = [m.element(b) for b in first]
    rounds = []
    for r in range(ROWS):
        ops = []
        for _ in range(rng.choice([0, 1, 1, 2, 2, 3, 4])):
            i = rng.choice([r, r, r, rng.randrange(ROWS)])
            size = len(rows[i][0])
            kinds = [1]
            if not s.whole and size:
                kinds += [2, 2, 2]
            if s.renew:
                kinds += [3, 3]
            if s.take and size and s.kinds[0] in ('opt', 'optitem'):
                kinds += [4]
            if s.vec == 'bounded':
                kinds += [9, 10] + ([6, 8] if size else []) + ([5, 5, 7] if size < 3 else [])
            k = rng.choice(kinds)
            j = rng.randrange(size + (k == 7)) if size + (k == 7) else 0
            b = rng.choice([0, 1, rng.randrange(top[s.kinds[0 if s.vec else min(j, n - 1)]])])
            op = [k, i, j, b] + (bits() if k == 1 else [])
            m.apply(rows, op)
            ops.append(op)
        rounds.append(ops)
    return first, rounds


RELEASED = 'an element that a for loop is reading was released'
HANDED = ('take() of', 'pop() of', 'remove() of')


def judge(shape, loop, mode, first, rounds, out, code):
    """(verdict, text); verdict None when the run is right."""
    s = SHAPES[shape]
    m = Model(shape, loop)
    rows = [m.element(b) for b in first]
    copied = loop in ('fixed', 'bounded', 'inner')
    held = s.held and loop != 'view'
    start = [m.objects(e) for e in rows]
    given = [[o for o, _ in e[0]] for e in rows]
    lines = out.split('\n')
    stopped = next((x for x in lines if x.startswith('iron: ')), None)
    if code != 0 and not stopped:
        return 'crash', 'exit %d' % code
    done = sum(1 for x in lines if x == 'op')
    count = 0
    for r, ops in enumerate(rounds):
        if not copied:
            given[r] = [o for o, _ in rows[r][0]]
        if copied:
            read = set().union(*start[r:])
        else:
            read = m.objects(rows[r])
        for op in ops:
            count += 1
            released, moved = m.apply(rows, op)
            hit = (released | moved) & read
            if stopped and count == done:
                if hit:
                    return None, 'stop'
                if mode == 'under' or RELEASED not in stopped and (
                        s.held and loop != 'view' or not any(x in stopped for x in HANDED)):
                    return None, 'other stop'
                return 'false stop', 'op %r of round %d: %s' % (op, r, stopped)
            own = {o for o in released & read if isinstance(o, str)}
            if (hit - m.boxed and not held and shape != 'mixed' and shape != 'nested' and not s.own) or own:
                # (a part the loop holds by its place may be released)
                if loop == 'view' or own or not any(k in ('item', 'shape', 'wide', 'optitem') for k in s.kinds):
                    return 'missed stop', 'op %r of round %d releases %r' % (op, r, sorted(map(str, hit)))
    if stopped:
        return 'false stop', 'after the last change: ' + stopped
    drops = collections.Counter()
    for x in lines:
        if x.startswith('drop '):
            drops[int(x[5:])] += 1
        elif x.startswith('read '):
            for w in x.split()[2:]:
                if ':' in w and drops[int(w.split(':')[0])]:
                    return 'stale read', x
            words = [int(w.split(':')[0]) if ':' in w else None for w in x.split()[2:]]
            if mode == 'after' and words != given[int(x.split()[1])]:
                return 'other value', '%s: the variable was given %r' % (x, given[int(x.split()[1])])
    if 'end' not in lines:
        return 'crash', 'no end'
    for o in range(1, m.n + 1):
        if drops[o] != 1:
            return 'lost', 'object %d dropped %d times' % (o, drops[o])
    return None, 'ran'


def groups(only):
    """(shape, loops of one program, the cells of it that are asked for)"""
    for shape, s in SHAPES.items():
        for loops in (tuple(x for x in LOOPS if x != 'view' and (x != 'soa' or not s.whole)), ('view',)):
            cells = [(x, m) for x in loops for m in MODES if only in '%s-%s-%s' % (shape, x, m)]
            # (a list of interface values has no view)
            if cells and not (loops == ('view',) and s.whole and s.kinds[0] == 'wide'):
                yield shape, loops, cells


def run_group(a, group):
    shape, loops, cells = group
    name = '%s_%s' % (shape, 'view' if loops == ('view',) else 'own')
    src = os.path.join(a.workdir, name + '.iron')
    exe = os.path.join(a.workdir, name)
    with open(src, 'w') as f:
        f.write(program(shape, loops))
    # (a view held while a function value runs is refused on every build; the
    # guard is what an accepted way to such a loop relies on)
    check = '--no-borrow-check' if loops == ('view',) else '--borrow-check=off'
    b = subprocess.run([a.ironc, 'build', check, src, '-o', exe], capture_output=True, text=True)
    if b.returncode:
        return collections.Counter({'refused': 1}), [(name, 'refused', (b.stdout + b.stderr)[:600], '')]
    tally, bad = collections.Counter(), []
    for loop, mode in cells:
        cell = '%s-%s-%s' % (shape, loop, mode)
        rng = random.Random('%s %d' % (cell, a.seed))
        for _ in range(a.scripts):
            first, rounds = script(rng, shape, loop)
            words = [loops.index(loop), MODES.index(mode)] + sum(first, [])
            for ops in rounds:
                words += sum(ops, []) + [0]
            text = ''.join('%d\n' % x for x in words)
            cmd = (['valgrind', '-q', '--error-exitcode=99'] if a.valgrind else []) + [exe]
            p = subprocess.run(cmd, input=text, capture_output=True, text=True, timeout=120)
            if a.valgrind and ('Invalid' in p.stderr or 'uninitialised' in p.stderr):
                verdict, what = 'memory error', p.stderr[:600]
            else:
                verdict, what = judge(shape, loop, mode, first, rounds, p.stdout + p.stderr, p.returncode)
            tally[verdict or what] += 1
            a.log.append('%s\t%r %r\t%s\n' % (cell, first, rounds, verdict or what))
            if verdict:
                bad.append((cell, verdict, what, '%r %r' % (first, rounds)))
    if not bad:
        os.remove(src)
        os.remove(exe)
    return tally, bad


def main():
    p = argparse.ArgumentParser()
    p.add_argument('ironc')
    p.add_argument('workdir')
    p.add_argument('-j', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '4')))
    p.add_argument('--scripts', type=int, default=40)
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--only', default='')
    p.add_argument('--valgrind', action='store_true')
    p.add_argument('--expect-false-stops', action='store_true')
    p.add_argument('--outcomes', help='write what each run did to this file')
    a = p.parse_args()
    os.makedirs(a.workdir, exist_ok=True)
    a.log = []
    total, failed, shown = collections.Counter(), 0, collections.Counter()
    with cf.ThreadPoolExecutor(a.j) as pool:
        for tally, bad in pool.map(lambda g: run_group(a, g), list(groups(a.only))):
            total += tally
            for cell, verdict, what, how in bad:
                if verdict == 'false stop' and a.expect_false_stops:
                    continue
                failed += 1
                shown[cell, verdict] += 1
                if shown[cell, verdict] <= 1:
                    print('FAIL %s: %s: %s\n     script %s' % (cell, verdict, what, how))
    if a.outcomes:
        with open(a.outcomes, 'w') as f:
            f.writelines(sorted(a.log))
    print('round_guard_value_matrix: %d programs run, %s' % (
        sum(total.values()), ', '.join('%s %d' % kv for kv in sorted(total.items()))))
    return 1 if failed or not total else 0


if __name__ == '__main__':
    sys.exit(main())
