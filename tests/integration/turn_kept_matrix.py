#!/usr/bin/env python3
"""The turns of a parallel `for` give a call what the program gives it (#4357).

An argument, or what a method is called on, is read before the later ones, and one of
those may change it: `last(l, grow(l, i))`. Whether the call then has the value from
before or the later one depends on the kind of value, on the parameter and on the change.
Each cell is a loop of four turns that writes the page which the call finds in X:

    kind     what X is (a list, an object, an interface value, an enum, ...)
    place    where it lies (a name, a field, behind a handle, in a list)
    how      how it is changed (an element, all of it, one more element, ...)
    call     who is given it (a function, a method, a function value, what a method is
             called on, an interface parameter), and where the change is made (a later
             argument, a callee that is an expression)
    change   each turn from the one page to its own, or the reverse, or nothing

The oracle is the program itself: all loops are built once without `parallel`, and each turn
prints the pages it writes. Two turns that write one page are a race, which every mode
refuses with E0380 or E0379; the other loops are correct, and accepted without the checker.
A list that is made shorter or moved while a call has it stops the program, which says
nothing about the turns.

  turn_kept_matrix.py IRONC [--only TEXT] [--verdicts]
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
val pages: [shared Page] = [PAGES]
func hit(n: Int) -> Int {
    val p = pages[n]
    p.n += 1
    HIT
    return n
}
func none() -> Int { return 0 }
interface Num {
    readonly func num() -> Int
    func put(n: Int)
    readonly func show(z: Int) -> Int
    func hits(z: Int) -> Int
}
object Cell impl Num {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
    readonly func show(z: Int) -> Int { return self.n }
    func hits(z: Int) -> Int { return hit(self.n) }
}
object Wide impl Num {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var n: Int
    init(n: Int) {
        self.a = 0
        self.b = 0
        self.c = 0
        self.d = 0
        self.e = 0
        self.f = 0
        self.n = n
    }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
    readonly func show(z: Int) -> Int { return self.n }
    func hits(z: Int) -> Int { return hit(self.n) }
}
object Named impl Num {
    var s: String
    var n: Int
    init(n: Int) {
        self.s = "a name {n}"
        self.n = n
    }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
    readonly func show(z: Int) -> Int { return self.n }
    func hits(z: Int) -> Int { return hit(self.n) }
}
object Listed impl Num {
    var l: [Int]
    init(n: Int) { self.l = [n] }
    readonly func num() -> Int { return self.l[self.l.len() - 1] }
    func put(n: Int) { self.l.push(n) }
    readonly func show(z: Int) -> Int { return self.l[self.l.len() - 1] }
    func hits(z: Int) -> Int { return hit(self.l[self.l.len() - 1]) }
}
object Outer {
    var c: Cell
    init(n: Int) { self.c = Cell(n) }
    readonly func show(z: Int) -> Int { return self.c.n }
    func hits(z: Int) -> Int { return hit(self.c.n) }
}
object Shown {
    var c: Num
    init(n: Int) { self.c = Cell(n) }
}
nocopy object Only impl Num {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func num() -> Int { return self.n }
    func put(n: Int) { self.n = n }
    readonly func show(z: Int) -> Int { return self.n }
    func hits(z: Int) -> Int { return hit(self.n) }
}
object Wrap {
    var u: Only
    var n: Int
    init(n: Int) {
        self.u = Only(n)
        self.n = n
    }
    readonly func show(z: Int) -> Int { return self.n }
    readonly func show_u(z: Int) -> Int { return self.u.n }
    func hits(z: Int) -> Int { return hit(self.n) }
    func hits_u(z: Int) -> Int { return hit(self.u.n) }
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
func of_num(x: Num?) -> Int {
    if x != null { return x.num() }
    return 3
}
func of_list(x: [Int]?) -> Int {
    if x != null { return x[x.len() - 1] }
    return 3
}
func of_pair(p: (Int, Int)) -> Int {
    val (a, b) = p
    return a
}
func of_option(c: Cell?) -> Int {
    if c != null { return c.n }
    return 3
}
'''

# kind: the type, the value that has the number N, how the number is read out of `x`,
# and the ways to change `x` to have the number `to`.
KINDS = {
    'number': ('Int', 'N', 'x', {'all': 'x = to'}),
    'list_first': ('[Int]', '[N, 3]', 'x[0]', {'element': 'x[0] = to', 'all': 'x = [to, 3]', 'set': 'x.set(0, to)', 'front': 'x.insert(0, to)'}),
    'list_last': ('[Int]', '[3, N]', 'x[x.len() - 1]', {'element': 'x[1] = to', 'all': 'x = [3, to]', 'more': 'x.push(to)', 'less': 'x[0] = to\n    val gone = x.pop()', 'more_less': 'x.push(to)\n    val gone = x.pop()', 'more_set': 'x.push(3)\n    x[1] = to', 'more_end': 'x.insert(2, to)', 'more_many': 'for k in range(4) { x.push(to) }', 'more_loop': 'for k in range(3) { x.push(k + 1) }\n    x.push(to)', 'more_twice': 'x.push(3)\n    x.push(to)'}),
    'list_length': ('[Int]', 'filled(N)', 'x.len()', {'all': 'x = filled(to)'}),
    'strings_length': ('[String]', 'texts(N)', 'x.len()', {'all': 'x = texts(to)'}),
    'objects_last': ('[Cell]', '[Cell(3), Cell(N)]', 'x[x.len() - 1].n', {'inside': 'x[1].n = to', 'element': 'x[1] = Cell(to)', 'all': 'x = [Cell(3), Cell(to)]', 'more': 'x.push(Cell(to))'}),
    'fixed': ('[Int; 2]', '[N, 3]', 'x[0]', {'element': 'x[0] = to', 'all': 'x = [to, 3]'}),
    'object': ('Cell', 'Cell(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = Cell(to)'}),
    'wide': ('Wide', 'Wide(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = Wide(to)'}),
    'named': ('Named', 'Named(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = Named(to)'}),
    'listed': ('Listed', 'Listed(N)', 'x.l[x.l.len() - 1]', {'inside': 'x.l[0] = to', 'list': 'x.l = [to]', 'more': 'x.l.push(to)', 'all': 'x = Listed(to)'}),
    'outer': ('Outer', 'Outer(N)', 'x.c.n', {'deep': 'x.c.n = to', 'inside': 'x.c = Cell(to)', 'all': 'x = Outer(to)'}),
    'interface': ('Num', 'Cell(N)', 'x.num()', {'inside': 'x.put(to)', 'all': 'x = Cell(to)', 'other': 'x = Wide(to)'}),
    'interface_wide': ('Num', 'Wide(N)', 'x.num()', {'inside': 'x.put(to)', 'all': 'x = Wide(to)'}),
    'interface_list': ('Num', 'Listed(N)', 'x.num()', {'more': 'x.put(to)', 'all': 'x = Listed(to)'}),
    'interface_maybe': ('Num?', 'Cell(N)', 'of_num(x)', {'all': 'x = Cell(to)'}),
    'interface_field': ('Shown', 'Shown(N)', 'x.c.num()', {'deep': 'x.c.put(to)', 'inside': 'x.c = Cell(to)', 'all': 'x = Shown(to)'}),
    'handle': ('shared Cell', 'shared Cell(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = shared Cell(to)'}),
    'nocopy': ('Only', 'Only(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = Only(to)'}),
    'nocopy_field': ('Wrap', 'Wrap(N)', 'x.u.n', {'deep': 'x.u.n = to', 'inside': 'x.u = Only(to)', 'all': 'x = Wrap(to)'}),
    'nocopy_beside': ('Wrap', 'Wrap(N)', 'x.n', {'inside': 'x.n = to', 'all': 'x = Wrap(to)'}),
    'rows': ('[[Int]]', '[[3, N]]', 'x[0][x[0].len() - 1]', {'more': 'x[0].push(to)', 'element': 'x[0][1] = to'}),
    'list_maybe': ('[Int]?', '[3, N]', 'of_list(x)', {'all': 'x = [3, to]'}),
    'enum': ('Kind', 'Kind.Is(N)', 'of_kind(x)', {'all': 'x = Kind.Is(to)'}),
    'option': ('Cell?', 'Cell(N)', 'of_option(x)', {'all': 'x = Cell(to)'}),
    'tuple': ('(Int, Int)', '(N, 3)', 'of_pair(x)', {'all': 'x = (to, 3)'}),
    'map': ('Map[Int, Int]', 'mapped(N)', 'x.get_or(0, 3)', {'element': 'x.put(0, to)', 'all': 'x = mapped(to)'}),
}
HEAD += '''func filled(n: Int) -> [Int] {
    var l: [Int] = []
    for i in range(n) { l.push(7) }
    return l
}
func texts(n: Int) -> [String] {
    var l: [String] = []
    for i in range(n) { l.push("x") }
    return l
}
func mapped(n: Int) -> Map[Int, Int] {
    var m = Map[Int, Int]()
    m.put(0, n)
    return m
}
func b_shown(x: Num, z: Int) -> Int { return hit(x.num()) }
func b_shown_one(x: Num) -> Int { return hit(x.num()) }
func g_shown(z: Int) -> func(Num) -> Int { return b_shown_one }
'''
# A list that grew, read in another way.
READS = {
    'sum': ('x.sum()', None),
    'len_of': ('len(x) - 1 + x[0]', None),
    'get': ('r_get(x)', 'return x.get(x.len() - 1)'),
    'loop': ('r_loop(x)', 'var s = 0\n    for e in x { s += e }\n    return s'),
    'by_index': ('r_by_index(x)', 'var s = 0\n    for k in range(x.len()) { s += x[k] }\n    return s'),
    'while': ('r_while(x)', 'var s = 0\n    var k = 0\n    while k < x.len() {\n        s += x[k]\n        k += 1\n    }\n    return s'),
    'slice': ('r_slice(x)', 'val part = x[0..x.len()]\n    return part[part.len() - 1]'),
    'slice_open': ('r_slice_open(x)', 'val part = x[0..]\n    return part[part.len() - 1]'),
    'copy': ('r_copy(x)', 'var own = x.copy()\n    own.push(0)\n    return own[own.len() - 2]'),
    'view': ('r_view(x)', 'return r_viewed(x.view())'),
    'to_view': ('r_to_view(x)', 'return r_viewed(x)'),
    'contains': ('r_contains(x)', 'if x.contains(0) { return 0 }\n    return x[0]'),
    'map': ('r_map(x)', 'val m = x.map(func(e: Int) -> Int { return e })\n    return m[m.len() - 1]'),
    'reduce': ('x.reduce(0, func(a: Int, b: Int) -> Int { return a + b })', None),
    'closure': ('r_closure(x)', 'return r_run(func() -> Int { return x[x.len() - 1] })'),
    'passed_on': ('r_loop(x)', None),
    'kept': ('r_kept(x)', 'var h = Listed(0)\n    h.l = x.copy()\n    return h.num()'),
}
for _k, (_read, _body) in READS.items():
    KINDS['read_' + _k] = ('[Int]', '[N]', _read, {'more': 'x.push(to)', 'element': 'x[0] = to', 'more_loop': 'for k in range(3) { x.push(to) }'})
    KINDS['part_' + _k] = ('Listed', 'Listed(N)', re.sub(r'\bx\b', 'x.l', _read), {'more': 'x.l.push(to)'})
    if _body:
        HEAD += 'func r_%s(x: [Int]) -> Int {\n    %s\n}\n' % (_k, _body)
HEAD += 'func r_run(f: func() -> Int) -> Int { return f() }\n'
HEAD += 'func r_viewed(x: View[Int]) -> Int { return x[x.len() - 1] }\n'

OBJECTS = ('Cell', 'Wide', 'Named', 'Listed', 'Outer', 'Only', 'Wrap')

# What the cells of one kind need.
OF_KIND = {}
for _k, (_t, _make, _read, _how) in KINDS.items():
    _of = 'object Taker_%s {\n    val k: Int\n    init() { self.k = 0 }\n' % _k
    _of += '    readonly func t_%s(x: %s, z: Int) -> Int { return %s }\n}\n' % (_k, _t, _read)
    _of += 'func b_%s(x: %s, z: Int) -> Int { return hit(%s) }\n' % (_k, _t, _read)
    _of += 'func o_%s(x: %s) -> Int { return hit(%s) }\n' % (_k, _t, _read)
    _of += 'func g_%s(z: Int) -> func(%s) -> Int { return o_%s }\n' % (_k, _t, _k)
    _of += 'object In_%s {\n    var v: %s\n    init(n: Int) { self.v = %s }\n}\n' % (_k, _t, re.sub(r'\bN\b', 'n', _make))
    _of += 'func p_%s(var x: %s, z: Int) -> Int { return hit(%s) }\n' % (_k, _t, _read)
    _of += 'object Near_%s {\n    var o: In_%s\n    init(n: Int) { self.o = In_%s(n) }\n}\n' % (_k, _k, _k)
    _of += 'func around_%s(var x: In_%s, to: Int) -> Int {\n    x = In_%s(to)\n    return 0\n}\n' % (_k, _k, _k)
    if _t not in ('(Int, Int)',):
        _of += 'func fixed_%s(var x: [%s; 1], to: Int) -> Int {\n    x = [%s]\n    return 0\n}\n' % (_k, _t, re.sub(r'\bN\b', 'to', _make))
    _of += 'object Init_%s {\n    val r: Int\n    init(x: %s, z: Int) { self.r = %s }\n}\n' % (_k, _t, _read)
    for _h, _s in _how.items():
        if _t in OBJECTS and _h != 'all':
            _of += 'func w_%s_%s(h: shared %s, to: Int) -> Int {\n    %s\n    return 0\n}\n' % (_k, _h, _t, re.sub(r'\bx\b', 'h', _s))
        _of += 'func s_%s_%s(var x: %s, to: Int) -> Int {\n    %s\n    return 0\n}\n' % (_k, _h, _t, _s)
        _of += 'func l_%s_%s(x: %s, h: shared In_%s, to: Int) -> Int {\n    val z = s_%s_%s(h.v, to)\n    return hit(%s)\n}\n' % (_k, _h, _t, _k, _k, _h, _read)
        if _k in ('object', 'wide', 'named', 'listed', 'nocopy'):
            _of += 'func i_%s_%s(x: Num, h: shared In_%s, to: Int) -> Int {\n    val z = s_%s_%s(h.v, to)\n    return hit(x.num())\n}\n' % (_k, _h, _k, _k, _h)
    OF_KIND[_k] = _of

# `main` makes so many objects while an argument waits that they are numbered anew.
OF_KIND['packed'] = OF_KIND['nocopy'] + OF_KIND['object'] + '''func read_one(x: Only, z: Int) -> Int { return x.n }
func refill(o: shared In_object) -> Int {
    for k in range(100) { o.v = Cell(2) }
    return 0
}
func churn(h: shared In_nocopy, o: shared In_object, to: Int) -> Int {
    for k in range(130) { h.v = Only(to) }
    return refill(o) + refill(o)
}
'''

PLACES = {
    'name': ('var v: TYPE = %s', 'v'),
    'field': ('var o = In_KIND(%s)', 'o.v'),
    'handle': ('val h = shared In_KIND(%s)', 'h.v'),
    'element': ('var vs: [TYPE] = [%s]', 'vs[0]'),
    'fixed': ('var vs: [TYPE; 1] = [%s]', 'vs[0]'),
    'nested': ('val h = shared Near_KIND(%s)', 'h.o.v'),
    'itself': ('val h = shared %s', 'h'),   # (the handle to it, and not a place behind one)
    'outside': ('val h = hs[i]', 'h.v'),   # (an object made before the loop, one for each turn)
}
CALLS = {
    'function': 'b_KIND(X, SET)',
    'method': 'hit(taker.t_KIND(X, SET))',
    'value': 'bs[0](X, SET)',
    'callee': 'g_KIND(SET)(X)',
    'init': 'hit(Init_KIND(X, SET).r)',
}
AS_INTERFACE = {'shown': 'b_shown(X, SET)', 'shown_callee': 'g_shown(SET)(X)'}
ON_IT = {'receiver': 'hit(X.show(SET))', 'receiver_var': 'X.hits(SET)'}
CHANGES = {'to_own': ('0', 'i'), 'to_one': ('i', '0'), 'own': ('i', None), 'one': ('0', None)}
GAPS = set()


def cells():
    for (call, text), (change, first, to) in itertools.product((('function', 'read_one(h.v, SET)'), ('receiver', 'h.v.show(SET)')), (('to_own', 0, 1), ('to_one', 1, 0))):
        yield 'packed-handle-all-%s-%s' % (call, change), [
            '^val h = shared In_nocopy(%d)' % first, '^val o = shared In_object(2)', '^val n = ' + text.replace('SET', 'churn(h, o, %d)' % to), 'hit(i * n)']
    for kind, place in itertools.product(KINDS, PLACES):
        of, made, _, ways = KINDS[kind]
        if kind.startswith(('read_', 'part_')) and place not in ('name', 'handle'):
            continue
        if kind == 'tuple' and place in ('element', 'fixed'):   # E0202
            continue
        if place == 'itself' and (of not in OBJECTS or kind.startswith('part_')):
            continue
        calls = dict(CALLS) if place == 'name' else {'function': CALLS['function']}
        if kind in ('object', 'wide', 'named', 'listed', 'nocopy'):
            calls.update(AS_INTERFACE)
        if kind in ('object', 'wide', 'named', 'listed', 'outer'):
            calls.update(ON_IT)
        if kind in ('handle', 'nocopy', 'nocopy_beside', 'interface', 'interface_wide', 'interface_list'):
            calls.update(ON_IT)
        if kind == 'nocopy_field':
            calls['receiver'] = 'hit(X.show_u(SET))'
            calls['receiver_var'] = 'X.hits_u(SET)'
        calls['var'] = 'p_KIND(X, SET)'
        if place in ('handle', 'outside'):
            calls['late'] = ''
            if kind in ('object', 'wide', 'named', 'listed', 'nocopy'):
                calls['late_shown'] = ''
        if place == 'itself':
            calls = {c: t for c, t in calls.items() if c.startswith('receiver')}
        line, x = (s.replace('TYPE', of).replace('KIND', kind) for s in PLACES[place])
        for (call, text), change in itertools.product(calls.items(), CHANGES):
            at_first, to = CHANGES[change]
            if not to and place not in ('name', 'itself'):   # (where it lies makes no difference)
                continue
            around = ['around'] if place in ('field', 'fixed', 'nested') else []   # (what X lies in is replaced)
            for how in [*ways, *around] if to else ['none']:
                if place == 'itself' and how == 'all':
                    continue
                sets = 's_%s_%s(%s, %s)' % (kind, how, x, to) if to else 'none()'
                if how == 'around':
                    sets = '%s_%s(%s, %s)' % ('fixed' if place == 'fixed' else 'around', kind, {'field': 'o', 'nested': 'h.o', 'fixed': 'vs'}[place], to)
                if place == 'itself':
                    sets = sets.replace('s_', 'w_', 1)
                before = {'method': 'val taker = Taker_%s()' % kind, 'value': 'val bs = [b_%s]' % kind}.get(call, '')
                if place == 'outside':
                    start = line
                    made_first = '^val hs = [%s]' % ', '.join('shared In_%s(%s)' % (kind, n if at_first == 'i' else 0) for n in range(4))
                else:
                    start = line % (at_first if place in ('field', 'handle', 'nested') else re.sub(r'\bN\b', at_first, made))
                    made_first = ''
                if call in ('late', 'late_shown'):   # (the callee makes the change)
                    if not to:
                        continue
                    text = '%s_%s_%s(X, h, %s)' % ('l' if call == 'late' else 'i', kind, how, to)
                yield '-'.join((kind, place, how, call, change)), [made_first, start, before, text.replace('KIND', kind).replace('X', x).replace('SET', sets)]


def body(lines, parallel):
    first = ''.join('    %s\n' % s[1:] for s in lines if s.startswith('^'))
    text = ''.join('        %s\n' % s for s in lines[:-1] if s and not s.startswith('^'))
    say = '' if parallel else '        println("turn")\n'
    return '%s    for i in range(4)%s {\n%s%s        val z = %s\n    }\n' % (first, ' parallel' if parallel else '', say, text, lines[-1])


def head(hit, kinds):
    if 'packed' in kinds:
        kinds = [k for k in kinds if k not in ('nocopy', 'object')]
    return HEAD.replace('    HIT\n', hit).replace('PAGES', ', '.join(['shared Page(0)'] * 16)) + ''.join(OF_KIND[k] for k in kinds)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--only', default='')
    ap.add_argument('--part', default='0/1', help='K/N: every Nth loop from the one K on')
    ap.add_argument('--verdicts', action='store_true')
    ap.add_argument('--values', action='store_true', help='print which value each call has, and stop')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split('/'))
    todo = [c for c in cells() if re.search(a.only, c[0])][part::parts]
    with tempfile.TemporaryDirectory() as folder:
        def run(k):   # one program for every 16th loop
            own = todo[k::16]
            src = 'import os\n' + head('    println("hit {n}")\n', sorted({c[0].split('-')[0] for c in own}))
            src += ''.join('func cell_%d() {\n%s}\n' % (n, body(lines, False)) for n, (_, lines) in enumerate(own))
            src += 'func main() {\n    val from = OS.env_or("KEPT_FROM", "0").to_int_or(0)\n'
            src += ''.join('    if from <= %d {\n        println("cell")\n        cell_%d()\n    }\n' % (n, n) for n in range(len(own))) + '}\n'
            path = os.path.join(folder, 'all%d.iron' % k)
            with open(path, 'w') as f:
                f.write(src)
            p = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', path[:-5]], capture_output=True, text=True, timeout=600)
            if p.returncode:
                return ['FAILED to build: ' + (p.stdout + p.stderr)[:3000]] * len(own)
            outs = []
            while len(outs) < len(own):   # (a list that is changed while a call has it stops the program: on with the next loop)
                p = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=60, env=dict(os.environ, KEPT_FROM=str(len(outs))))
                outs += p.stdout.split('cell\n')[1:] or ['']
                if p.returncode:
                    outs[-1] = 'stops' if 'is in use' in p.stderr else 'FAILED ' + p.stderr[:300]
            return outs

        ran = [None] * len(todo)
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for k, outs in enumerate(pool.map(run, range(16))):
                ran[k::16] = outs
        for (name, _), out in zip(todo, ran):
            if out.startswith('FAILED') or (out != 'stops' and out.count('turn\n') != 4):
                print('%s does not run: %s' % (name, out))
                return 1
        if a.values:
            for (name, _), out in zip(todo, ran):
                change = name.split('-')[-1]
                turns = [re.findall(r'hit (\d+)', t) for t in out.split('turn\n')[1:]]
                own = turns == [['0'], ['1'], ['2'], ['3']]
                one = turns == [['0']] * 4
                print('%-50s %s' % (name, 'stops' if out == 'stops' else {('to_own', True, False): 'later', ('to_one', True, False): 'before', ('to_own', False, True): 'before', ('to_one', False, True): 'later'}.get((change, own, one), 'own' if own else 'one' if one else turns)))
            return 0

        def verdict(n):
            name, lines = todo[n]
            turns = [set(re.findall(r'hit (\d+)', t)) for t in ran[n].split('turn\n')[1:]]
            race = any(x & y for x, y in itertools.combinations(turns, 2))
            path = os.path.join(folder, 'c%d.iron' % n)
            text = head('', [name.split('-')[0]]) + 'func main() {\n%s    println("{pages[0].n}")\n}\n' % body(lines, True)
            with open(path, 'w') as f:
                f.write(text)
            said = []
            for mode in ('off', 'on'):
                p = subprocess.run([ironc, 'check', '--no-cache', '--borrow-check=' + mode, path], capture_output=True, text=True, timeout=120)
                codes = set(re.findall(r'error\[(E\d+)\]', p.stdout + p.stderr))
                said.append(codes if p.returncode else {'rc=0'} | codes if codes else codes)
            threads = {'E0379', 'E0380'}
            bad = []
            if race and not said[0]:
                bad.append('a race is accepted')
            if not race and said[0] and '-outside-' not in name:   # (which object a turn has is not told there)
                bad.append('a correct loop is refused')
            if said[0] - threads:
                bad.append('another error')
            if race and not said[1]:
                bad.append('a race is accepted with the checker')
            if name in GAPS:
                bad = [] if bad == ['a race is accepted'] else bad or ['listed as a gap, and right']
            return name, race, said, bad, body(lines, True)

        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            rows = list(pool.map(verdict, [n for n in range(len(todo)) if ran[n] != 'stops']))   # (which has no answer to compare)
    failed = 0
    for name, race, said, bad, text in rows:
        if a.verdicts or bad:
            print('%-50s %-5s off %s on %s%s' % (name, 'race' if race else 'right', sorted(said[0]), sorted(said[1]), '' if not bad else '  FAIL: ' + '; '.join(bad)))
        if bad and a.verdicts:
            print(text)
        failed += bool(bad)
    races = sum(r[1] for r in rows)
    print('turn_kept_matrix %s: %d races, %d correct loops, %d that stop, %d gaps, %d wrong' % (
        'FAILED' if failed or not rows else 'OK', races, len(rows) - races, len(todo) - len(rows), len(GAPS), failed))
    return 1 if failed or not rows else 0


if __name__ == '__main__':
    sys.exit(main())
