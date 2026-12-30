#!/usr/bin/env python3
"""What a function does with the result of a function it is given (#3699).

`f(k())` and `f().v += 1`, where `f` and `k` are parameters: only the caller
knows which object comes out. The thread rule (manual 6.9.8) follows it as it
follows a handle the caller gives. Each way to use the result is crossed with
each way to write the function that gives it, beside a task that reads or
writes the same object. A race must be E0379 or E0380 in a function marked
`//iron:borrow`, with `--borrow-check=on` and with `strict`; the neighbours
have nothing to race on and must pass.

    function_result_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PRELUDE = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    func up() { self.v += 1 }
}
object Pot {
    var n: Int
    init(n: Int) { self.n = n }
}
object Holder { val c: shared Cell }
object Tray {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
}
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s += c.v }
    return s
}
func add(c: shared Cell) { for k in range(20000) { c.v += 1 } }
func pour(b: shared Pot) { for k in range(20000) { b.n += 1 } }
func poke(c: shared Cell) { %s }
val g = shared Cell(0)
func get() -> shared Cell { return g }
func fresh() -> shared Cell { return shared Cell(7) }
func wrap() -> Holder { return Holder(g) }
func maybe() -> shared Cell? { return g }
func many() -> [shared Cell] { return [g] }
func fresh_wrap() -> Holder { return Holder(shared Cell(7)) }
func fresh_maybe() -> shared Cell? { return shared Cell(7) }
func fresh_many() -> [shared Cell] { return [shared Cell(7)] }
'''
MAKER = 'func maker(c: shared Cell) -> func() -> shared Cell { return func() -> shared Cell { return c } }\n'
WRITE, READ = 'c.v += 1', 'println("{c.v}")'

# How the function uses the result of its parameter: declarations and the
# call. {K} is the function given, {W} what is done to the object `c`.
CELL, HOLDER, OPT, LIST = 'cell', 'holder', 'optional', 'list'
F = 'k: func() -> shared Cell'
P = 'f: func(shared Cell) -> Void'
USES = {
    'given':        (CELL, f'func ap({P}, {F}) {{ f(k()) }}\n', 'ap(poke, {K})'),
    'given_first':  (CELL, f'func ap({F}, {P}) {{ f(k()) }}\n', 'ap({K}, poke)'),
    'given_named':  (CELL, f'func ap({P}, {F}) {{\n    val c = k()\n    f(c)\n}}\n', 'ap(poke, {K})'),
    'given_lambda': (CELL, f'func ap({P}, {F}) {{ f(k()) }}\n', 'ap(func(c: shared Cell) { {W} }, {K})'),
    'given_deep':   (CELL, f'func ap({P}, {F}) {{ f(k()) }}\nfunc outer({P}, {F}) {{ ap(f, k) }}\n', 'outer(poke, {K})'),
    'given_half':   (CELL, f'func ap({P}, {F}) {{ f(k()) }}\nfunc outer({F}) {{ ap(poke, k) }}\n', 'outer({K})'),
    'given_method': (CELL, f'object Run {{\n    val n: Int\n    func ap({P}, {F}) {{ f(k()) }}\n}}\n', 'var r = Run(1)\nr.ap(poke, {K})'),
    'given_generic': (CELL, 'func ap[T](f: func(T) -> Void, k: func() -> T) { f(k()) }\n', 'ap(poke, {K})'),
    'given_global': (CELL, f'val G: func(shared Cell) -> Void = poke\nfunc ap({F}) {{ G(k()) }}\n', 'ap({K})'),
    'given_through': (CELL, f'func ap({P}, i: func(shared Cell) -> shared Cell, {F}) {{ f(i(k())) }}\nfunc same(c: shared Cell) -> shared Cell {{ return c }}\n', 'ap(poke, same, {K})'),
    'given_itself': (CELL, f'func take(k: func() -> shared Cell) {{\n    val c = k()\n    {{W}}\n}}\nfunc ap(f: func(func() -> shared Cell) -> Void, {F}) {{ f(k) }}\n', 'ap(take, {K})'),
    'direct':       (CELL, f'func ap({F}) {{ {{D}} }}\n', 'ap({K})'),
    'named':        (CELL, f'func ap({F}) {{\n    val c = k()\n    {{W}}\n}}\n', 'ap({K})'),
    'assigned':     (CELL, f'func ap({F}) {{\n    var c = shared Cell(1)\n    c = k()\n    {{W}}\n}}\n', 'ap({K})'),
    'renamed_param': (CELL, f'func ap({F}) {{\n    val h = k\n    val c = h()\n    {{W}}\n}}\n', 'ap({K})'),
    'callee':       (CELL, f'func ap({F}) {{ poke(k()) }}\n', 'ap({K})'),
    'method':       (CELL, f'object Run {{\n    val n: Int\n    func ap({F}) {{\n        val c = k()\n        {{W}}\n    }}\n}}\n', 'var r = Run(1)\nr.ap({K})'),
    'deep':         (CELL, f'func ap({F}) {{\n    val c = k()\n    {{W}}\n}}\nfunc outer({F}) {{ ap(k) }}\n', 'outer({K})'),
    'in_callee':    (CELL, f'func ap({F}) {{\n    val c = k()\n    {{W}}\n}}\nfunc mid() {{ ap({{K}}) }}\n', 'mid()'),
    'returned':     (CELL, f'func ap({F}) -> shared Cell {{ return k() }}\n', 'poke(ap({K}))'),
    'returned_named': (CELL, f'func ap({F}) -> shared Cell {{ return k() }}\n', 'val c = ap({K})\n{W}'),
    'returned_deep': (CELL, f'func ap({F}) -> shared Cell {{ return k() }}\nfunc run({F}) {{ poke(ap(k)) }}\n', 'run({K})'),
    'returned_in':  (CELL, f'func ap({F}) -> Holder {{ return Holder(k()) }}\n', 'val h = ap({K})\nval c = h.c\n{W}'),
    'stored':       (CELL, f'func ap(b: shared Tray, {F}) {{ b.c = k() }}\n', 'val y = shared Tray(shared Cell(1))\nap(y, {K})\nval c = y.c\n{W}'),
    'field':        (CELL, 'object Hook { val f: func() -> shared Cell }\nfunc run(h: Hook) {\n    val f = h.f\n    val c = f()\n    {W}\n}\n', 'run(Hook({K}))'),
    'list_of':      (CELL, 'func run(l: [func() -> shared Cell]) {\n    for f in l {\n        val c = f()\n        {W}\n    }\n}\n', 'run([{K}])'),
    'closure':      (CELL, f'func ap({F}) {{\n    val r = func() {{\n        val c = k()\n        {{W}}\n    }}\n    r()\n}}\n', 'ap({K})'),
    'holder':       (HOLDER, 'func ap(k: func() -> Holder) {\n    val c = k().c\n    {W}\n}\n', 'ap({K})'),
    'holder_given': (HOLDER, f'func ap({P}, k: func() -> Holder) {{ f(k().c) }}\n', 'ap(poke, {K})'),
    'optional':     (OPT, 'func ap(k: func() -> shared Cell?) {\n    val c = k()\n    if c != null { {W} }\n}\n', 'ap({K})'),
    'list':         (LIST, 'func ap(k: func() -> [shared Cell]) {\n    for c in k() { {W} }\n}\n', 'ap({K})'),
}

# The function that gives the object: a race when it is that of `g`, or of
# the local `cell`, and none when it is new. (setup, text, extra declarations)
GIVES = {
    CELL: {
        'getter':  ('', 'get', ''),
        'lambda':  ('', 'func() -> shared Cell { return g }', ''),
        'local':   ('val q = get', 'q', ''),
        'global':  ('', 'Q', 'val Q: func() -> shared Cell = get\n'),
        'global_lambda': ('', 'Q', 'val Q: func() -> shared Cell = func() -> shared Cell { return g }\n'),
        'made':    ('', 'maker(g)', MAKER),
        'listed':  ('', 'L[0]', 'val L: [func() -> shared Cell] = [get]\n'),
    },
    HOLDER: {'getter': ('', 'wrap', ''), 'lambda': ('', 'func() -> Holder { return Holder(g) }', '')},
    OPT:    {'getter': ('', 'maybe', ''), 'lambda': ('', 'func() -> shared Cell? { return g }', '')},
    LIST:   {'getter': ('', 'many', ''), 'lambda': ('', 'func() -> [shared Cell] { return [g] }', '')},
}
NEW = {CELL: 'fresh', HOLDER: 'fresh_wrap', OPT: 'fresh_maybe', LIST: 'fresh_many'}
OWN = {   # a closure that gives the local `cell`
    CELL: 'func() -> shared Cell { return cell }', HOLDER: 'func() -> Holder { return Holder(cell) }',
    OPT: 'func() -> shared Cell? { return cell }', LIST: 'func() -> [shared Cell] { return [cell] }',
}

READER = 'val t = spawn("t") { println("{look(a)}") return 0 }\n'
WRITER = 'val t = spawn("t") { add(a) return 0 }\n'

AP = 'func ap(k: func() -> shared Cell) { k().v += 1 }\n'
HOOK = 'object Hook { val f: func() -> shared Cell }\n'
REG = ('object Reg {\n    val c: shared Cell\n    init(k: func() -> shared Cell) { self.c = k() }\n'
       '    func hit() { self.c.v += 1 }\n}\n')
KEEP = ('object Keep {\n    val f: func() -> shared Cell\n    init(k: func() -> shared Cell) { self.f = k }\n'
        '    func hit() {\n        val f = self.f\n        f().v += 1\n    }\n}\n')
AT = 'func at(i: Int) -> shared Cell { return g }\n'
# Other ways for the result to come to a write, each on its own.
MORE = {
    'made_by_function': ('func mk() -> func() -> shared Cell { return get }\n' + AP, 'ap(mk())'),
    'made_in_callee':   ('func mk() -> func() -> shared Cell { return get }\nfunc run() {\n    val f = mk()\n    f().v += 1\n}\n', 'run()'),
    'function_of_function': ('func mk() -> func() -> shared Cell { return get }\nfunc ap(k: func() -> func() -> shared Cell) {\n    val f = k()\n    f().v += 1\n}\n', 'ap(mk)'),
    'interface':   ('interface Src { func go(k: func() -> shared Cell) }\nobject A impl Src {\n    val n: Int\n    func go(k: func() -> shared Cell) { k().v += 1 }\n}\n', 'var s: Src = A(1)\ns.go(get)'),
    'init':        (REG, 'var r = Reg(get)\nr.hit()'),
    'init_callee': (REG + 'func run(k: func() -> shared Cell) {\n    var r = Reg(k)\n    r.hit()\n}\n', 'run(get)'),
    'kept':        (KEEP, 'var r = Keep(get)\nr.hit()'),
    'kept_callee': (KEEP + 'func run() {\n    var r = Keep(get)\n    r.hit()\n}\n', 'run()'),
    'global_object': (HOOK + 'val H = Hook(get)\nfunc run() {\n    val f = H.f\n    f().v += 1\n}\n', 'run()'),
    'global_list': ('val L: [func() -> shared Cell] = [get]\nfunc run() { L[0]().v += 1 }\n', 'run()'),
    'global_loop': ('val L: [func() -> shared Cell] = [get]\nfunc run() { for f in L { f().v += 1 } }\n', 'run()'),
    'field_call':  (HOOK + 'func run(h: Hook) { h.f().v += 1 }\n', 'run(Hook(get))'),
    'map':         (AT + 'func run(l: [Int], k: func(Int) -> shared Cell) {\n    var r = l.map(k)\n    r[0].v += 1\n}\n', 'run([1], at)'),
    'map_named':   (AT + 'func run() {\n    var r = [1].map(at)\n    r[0].v += 1\n}\n', 'run()'),
    'middle':      ('func ap(f: func(shared Cell) -> Void, i: func(shared Cell) -> shared Cell, k: func() -> shared Cell) { f(i(k())) }\nfunc same(c: shared Cell) -> shared Cell { return g }\n', 'ap(poke, same, fresh)'),
    'var_param':   ('func ap(var c: shared Cell, k: func() -> shared Cell) { c = k() }\nfunc run(k: func() -> shared Cell) {\n    var c = shared Cell(1)\n    ap(c, k)\n    c.v += 1\n}\n', 'run(get)'),
    'recursive':   ('func ap(k: func() -> shared Cell, n: Int) { if n == 0 { k().v += 1 } else { ap(k, n - 1) } }\n', 'ap(get, 3)'),
    'wrapped':     (AP + 'func outer(k: func() -> shared Cell) { ap(func() -> shared Cell { return k() }) }\n', 'outer(get)'),
    'tuple':       ('func two() -> (shared Cell, Int) { return (g, 1) }\nfunc ap(k: func() -> (shared Cell, Int)) {\n    val (c, n) = k()\n    c.v += n\n}\n', 'ap(two)'),
    'generic':     ('func ap[T](k: func() -> T) -> T { return k() }\nfunc run() { ap(get).v += 1 }\n', 'run()'),
    'weak':        ('func gw() -> weak Cell { return g.weak() }\nfunc ap(k: func() -> weak Cell) {\n    val c = k().shared()\n    if c != null { c.v += 1 }\n}\n', 'ap(gw)'),
    'branch':      ('func ap(k: func() -> shared Cell, b: Bool) {\n    var c: shared Cell? = null\n    if b { c = k() }\n    if c != null { c.v += 1 }\n}\n', 'ap(get, true)'),
    'pushed':      ('func ap(k: func() -> shared Cell) {\n    var l: [shared Cell] = []\n    l.push(k())\n    l[0].v += 1\n}\n', 'ap(get)'),
    'threadsafe':  ('func ap(k: threadsafe func() -> shared Cell) { k().v += 1 }\n', 'ap(get)'),
    'deferred':    ('func ap(k: func() -> shared Cell) {\n    defer k().v += 1\n    println("x")\n}\n', 'ap(get)'),
}
# The object is behind a handle to an interface value.
SHAPE = ('interface Tally {\n    func up()\n    readonly func now() -> Int\n}\nobject Num impl Tally {\n    var n: Int\n'
         '    init() { self.n = 0 }\n    func up() { self.n += 1 }\n    readonly func now() -> Int { return self.n }\n}\n'
         'func made() -> shared Tally {\n    var x: Tally = Num()\n    return shared x.copy()\n}\n'
         'val H = made()\nfunc gt() -> shared Tally { return H }\nfunc up(k: func() -> shared Tally) { k().up() }\n'
         'func now(k: func() -> shared Tally) { println("{k().now()}") }\n')
SHAPED = 'val d = H\nval t = spawn("t") { println("{d.now()}") return 0 }\n%s\nawait t'
# Nothing here writes the object of `g`.
APART = {
    'number':   ('func ap(k: func() -> Int) { println("{k()}") }\nfunc n() -> Int { return g.v }\n', 'ap(n)'),
    'new_node': ('func ap(k: func() -> shared Tray) { k().c = shared Cell(2) }\nfunc mk() -> shared Tray { return shared Tray(g) }\n', 'ap(mk)'),
    'unused':   ('func ap(k: func() -> shared Cell, f: func(shared Cell) -> Void) {\n    f(shared Cell(1))\n    println("{k().v}")\n}\n', 'ap(get, poke)'),
}
# The task and the code beside it are in the function that was given `k`.
TOLD = (HOOK + AP + 'func rd(k: func() -> shared Cell) { println("{k().v}") }\n'
        'func rt(k: threadsafe func() -> shared Cell) { println("{k().v}") }\n'
        'func fr(k: func() -> shared Pot) { k().n += 1 }\nfunc np() -> shared Pot { return shared Pot(1) }\n'
        'func run(h: Hook) {\n    val f = h.f\n    f().v += 1\n}\n')
TS = 'k: threadsafe func() -> shared Cell'
INSIDE = {
    'writes':    (True, F, 'val a = k()\n' + READER + 'ap(k)\nawait t', 'inner(get)'),
    'reads':     (True, F, 'val a = k()\n' + WRITER + 'rd(k)\nawait t', 'inner(get)'),
    'in_task':   (True, TS, 'val a = k()\nval t = spawn("t") { ap(k) return 0 }\nprintln("{look(a)}")\nawait t', 'inner(get)'),
    'held':      (True, 'h: Hook', 'val f = h.f\nval a = f()\n' + READER + 'run(h)\nawait t', 'inner(Hook(get))'),
    'threadsafe_reads': (True, TS, 'val a = k()\n' + WRITER + 'rt(k)\nawait t', 'inner(get)'),
    'threadsafe_both_read': (False, TS, 'val a = k()\n' + READER + 'rt(k)\nawait t', 'inner(get)'),
    'both_read': (False, F, 'val a = k()\n' + READER + 'rd(k)\nawait t', 'inner(get)'),
    'joined':    (False, F, 'val a = k()\n' + READER + 'await t\nap(k)', 'inner(get)'),
    'other_type': (False, F + ', p: func() -> shared Pot', 'val a = k()\n' + READER + 'fr(p)\nawait t', 'inner(get, np)'),
}

# Correct programs that are refused, each by a rule that was there before: a
# lambda is taken to write the global it names, and a function value to write
# the object that a closure of its type captured; two objects of one type
# that no name tells apart are one.
OVER = ({f'{how}.{who}.both_read' for how in USES for who in ('lambda', 'made', 'captured') if how != 'in_callee'} |
        {f'{how}.new.writes' for how in ('given_lambda', 'returned', 'returned_named', 'returned_in', 'stored')} |
        {'stored.getter.both_read', 'stored.local.both_read'} |
        # (a function kept in an object or a list may give what came out of a channel, #3898)
        {'field.new.writes', 'list_of.new.writes'})


def program(main, code, extra=''):
    body = ''.join('    ' + l + '\n' for l in main.strip('\n').split('\n'))
    return PRELUDE % code + extra + '//iron:borrow\nfunc main() {\n' + body + '}\n'


def fill(text, k, code):
    direct = 'k().v += 1' if code == WRITE else 'println("{k().v}")'
    return text.replace('{K}', k).replace('{W}', code).replace('{D}', direct)


def cells_of():
    bad, good = {}, {}
    for how, (kind, decls, call) in USES.items():
        for who, (setup, k, extra) in GIVES[kind].items():
            if how == 'in_callee' and setup:
                continue
            if how == 'stored' and who.startswith(('global', 'listed')):
                continue   # E0377: a function of a global is called with an object lent
            pre = 'val a = g\n' + (setup + '\n' if setup else '')
            n = f'{how}.{who}'
            w = (fill(call, k, WRITE), extra + fill(decls, k, WRITE))
            r = (fill(call, k, READ), extra + fill(decls, k, READ))
            bad[f'{n}.writes'] = program(pre + READER + w[0] + '\nawait t', WRITE, w[1])
            bad[f'{n}.reads'] = program(pre + WRITER + r[0] + '\nawait t', READ, r[1])
            good[f'{n}.both_read'] = program(pre + READER + r[0] + '\nawait t', READ, r[1])
            good[f'{n}.joined'] = program(pre + READER + 'await t\n' + w[0], WRITE, w[1])
            good[f'{n}.other_type'] = program('val b = shared Pot(0)\n' + (setup + '\n' if setup else '') +
                                              'val t = spawn("t") { pour(b) return 0 }\n' + w[0] + '\nawait t', WRITE, w[1])
        w = (fill(call, NEW[kind], WRITE), fill(decls, NEW[kind], WRITE))
        good[f'{how}.new.writes'] = program('val a = g\n' + READER + w[0] + '\nawait t', WRITE, w[1])
        if how == 'in_callee':
            continue
        pre = 'val cell = shared Cell(3)\nval a = cell\n'
        w = (fill(call, OWN[kind], WRITE), fill(decls, OWN[kind], WRITE))
        r = (fill(call, OWN[kind], READ), fill(decls, OWN[kind], READ))
        bad[f'{how}.captured.writes'] = program(pre + READER + w[0] + '\nawait t', WRITE, w[1])
        bad[f'{how}.captured.reads'] = program(pre + WRITER + r[0] + '\nawait t', READ, r[1])
        good[f'{how}.captured.both_read'] = program(pre + READER + r[0] + '\nawait t', READ, r[1])
        good[f'{how}.captured.joined'] = program(pre + READER + 'await t\n' + w[0], WRITE, w[1])
        # The same where the task runs the function.
        w = (fill(call, 'get', WRITE), fill(decls, 'get', WRITE))
        if kind == CELL and '\n' not in call:
            bad[f'{how}.in_task.writes'] = program('val t = spawn("t") { ' + w[0] + ' return 0 }\nprintln("{look(g)}")\nawait t', WRITE, w[1])
    # The function starts a task on the result.
    go = f'func ap({F}) {{\n    val c = k()\n    spawn("t") {{ %s return 0 }}\n}}\n'
    for who, (setup, k, extra) in GIVES[CELL].items():
        pre = setup + '\n' if setup else ''
        bad[f'starts.{who}.read'] = program(pre + f'ap({k})\nadd(g)', WRITE, extra + go % 'println("{look(c)}")')
        bad[f'starts.{who}.write'] = program(pre + f'ap({k})\nprintln("{{look(g)}}")', WRITE, extra + go % 'add(c)')
        good[f'starts.{who}.both_read'] = program(pre + f'ap({k})\nprintln("{{look(g)}}")', WRITE, extra + go % 'println("{look(c)}")')
        good[f'starts.{who}.before'] = program(pre + f'add(g)\nap({k})', WRITE, extra + go % 'println("{look(c)}")')
        good[f'starts.{who}.other_type'] = program(pre + f'val b = shared Pot(0)\nap({k})\npour(b)', WRITE, extra + go % 'add(c)')
    for name, (extra, call) in MORE.items():
        bad[f'more.{name}'] = program('val a = g\n' + READER + call + '\nawait t', WRITE, extra)
    bad['interface_handle.writes'] = program(SHAPED % 'up(gt)', WRITE, SHAPE)
    good['interface_handle.both_read'] = program(SHAPED % 'now(gt)', WRITE, SHAPE)
    for name, (extra, call) in APART.items():
        good[f'apart.{name}'] = program('val a = g\n' + READER + call + '\nawait t', WRITE, extra)
    for name, (want, params, body, call) in INSIDE.items():
        (bad if want else good)[f'inside.{name}'] = program(
            call, WRITE, TOLD + '//iron:borrow\nfunc inner(' + params + ') {\n' + body + '\n}\n')
    # The object is one that only the closure a global holds can give.
    for how, extra, call in (('beside', '', 'ap(S)'), ('in_callee', 'func mid() { ap(S) }\n', 'mid()')):
        bad[f'state.{how}'] = program('val a = S()\n' + READER + call + '\nawait t', WRITE,
                                      MAKER + 'val S: func() -> shared Cell = maker(shared Cell(0))\n' + TOLD + extra)
    # One function gives the object and another a new one: which of them is
    # written, or called at all, is the callee's to say.
    two = 'func ap(k: func() -> shared Cell, o: func() -> shared Cell) {\n    val c = k()\n    c.v += 1\n    println("{o().v}")\n}\n'
    text = 'val a = g\n' + READER + 'ap(%s)\nawait t'
    bad['two.written'] = program(text % 'get, fresh', WRITE, two)
    good['two.read'] = program(text % 'fresh, get', WRITE, two)
    apart = f'func ap({P}, {F}) {{\n    f(shared Cell(1))\n    println("{{k().v}}")\n}}\n'
    good['two.apart'] = program(text % 'poke, get', WRITE, apart)
    return bad, good


def check(ironc, path, mode):
    cmd = [ironc, 'check', path] + ([f'--borrow-check={mode}'] if mode else [])
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    text = r.stdout + r.stderr
    codes = sorted({w[6:11] for w in text.split('\n') if w.startswith('error[')})
    return r.returncode, codes, text


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    bad, good = cells_of()
    cells = ([('reject', n, p) for n, p in bad.items()] +
             [('over' if n in OVER else 'accept', n, p) for n, p in good.items()])
    cells = [c for c in cells if a.k in f'{c[0]}.{c[1]}']
    tmp = a.keep or tempfile.mkdtemp(prefix='function_result_')
    os.makedirs(tmp, exist_ok=True)
    jobs = []
    for want, name, text in cells:
        path = os.path.join(tmp, f'{want}.{name}.iron')
        with open(path, 'w') as f:
            f.write(text)
        jobs += [(want, name, path, mode) for mode in ('', 'on', 'strict')]

    def one(j):
        want, name, path, mode = j
        rc, codes, text = check(ironc, path, mode)
        ok = rc == 0 if want == 'accept' else rc != 0 and set(codes) <= {'E0379', 'E0380'}
        return ok, want, name, mode or 'marked', codes, rc
    wrong = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(one, jobs))
    for ok, want, name, mode, codes, rc in res:
        if a.list or not ok:
            print('ok  ' if ok else 'FAIL', want, name, f'[{mode}]', ','.join(codes) or ('accepted' if rc == 0 else f'rc {rc}'))
        wrong += not ok
    print(f'function_result_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
