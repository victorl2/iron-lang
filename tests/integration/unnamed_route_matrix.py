#!/usr/bin/env python3
"""Routes to an object a task shares that no name follows (#3673).

The thread rule (manual 6.9.8) compares what a task uses with what runs beside
it. Three routes to an object are not in the text of the code that runs:

  function  a function value: held by a global, by a list or an object of
            one, or given to a function that calls its parameter
  block     the `drop` or `copy` block of a type (#3684)
  handle    a `shared` handle to an interface value, under a second name
            (#3685)

Each route is written with code that starts a task, that reads and that
writes. A race must be E0379 or E0380 in a function marked `//iron:borrow` and
with `--borrow-check=on` and `strict`. The neighbours have nothing to race on
and must pass.

    unnamed_route_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

PRELUDE = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    readonly func peek() -> Int { return self.v }
}
object Holder { val c: shared Cell }
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s += c.v }
    return s
}
func add(c: shared Cell) { for k in range(20000) { c.v += 1 } }
val g = shared Cell(0)
object Pot {
    var n: Int
    init(n: Int) { self.n = n }
}
func pour(b: shared Pot) { for k in range(20000) { b.n += 1 } }
'''


def program(main, extra=''):
    body = ''.join('    ' + l + '\n' for l in main.strip('\n').split('\n'))
    return PRELUDE + extra + '//iron:borrow\nfunc main() {\n' + body + '}\n'


# A task that reads, or writes, the object of the global `g`, beside the text.
READER = 'val a = g\nval t = spawn("t") { println("{look(a)}") return 0 }\n%s\nawait t'
WRITER = 'val a = g\nval t = spawn("t") { add(a) return 0 }\n%s\nawait t'

# How a function value of no parameters is held, and the call that runs it.
# {F} is the text of the function, {N} its name when it is a named function.
HELD = {
    'direct':      ('func body() { %s }\n', 'body()'),
    'val_lambda':  ('val F: func() -> Void = func() { %s }\n', 'F()'),
    'var_lambda':  ('var F: func() -> Void = func() { %s }\n', 'val f = F\nf()'),
    'val_named':   ('func body() { %s }\nval F: func() -> Void = body\n', 'F()'),
    'untyped':     ('func body() { %s }\nval F = body\n', 'F()'),
    'second':      ('func body() { %s }\nval E: func() -> Void = body\nval F: func() -> Void = E\n', 'F()'),
    'local_copy':  ('func body() { %s }\nval F: func() -> Void = body\n', 'val f = F\nf()'),
    'in_callee':   ('val F: func() -> Void = func() { %s }\nfunc run() { F() }\n', 'run()'),
    'deep_callee': ('val F: func() -> Void = func() { %s }\nfunc run() { F() }\nfunc more() { run() }\n', 'more()'),
    'list':        ('func body() { %s }\nval L: [func() -> Void] = [body]\n', 'L[0]()'),
    'list_loop':   ('func body() { %s }\nval L: [func() -> Void] = [body]\n', 'for f in L { f() }'),
    'list_callee': ('func body() { %s }\nval L: [func() -> Void] = [body]\nfunc run() { for f in L { f() } }\n', 'run()'),
    'field':       ('func body() { %s }\nobject Hook { val f: func() -> Void }\nval H = Hook(body)\n', 'val f = H.f\nf()'),
    'field_callee': ('func body() { %s }\nobject Hook { val f: func() -> Void }\nval H = Hook(body)\nfunc run() { val f = H.f\n f() }\n', 'run()'),
    'param':       ('func body() { %s }\nfunc apply(f: func() -> Void) { f() }\n', 'apply(body)'),
    'param_lambda': ('func apply(f: func() -> Void) { f() }\n', 'apply(func() { %s })'),
    'param_deep':  ('func body() { %s }\nfunc apply(f: func() -> Void) { f() }\nfunc outer(f: func() -> Void) { apply(f) }\n', 'outer(body)'),
    'param_global': ('func body() { %s }\nval F: func() -> Void = body\nfunc apply(f: func() -> Void) { f() }\n', 'apply(F)'),
    'param_field': ('func body() { %s }\nobject Hook { val f: func() -> Void }\nfunc run(h: Hook) { val f = h.f\n f() }\n', 'run(Hook(body))'),
}

# How a function is handed the global `g` by the code that calls it.
GIVEN = {
    'direct':       ('', 'poke(%s)'),
    'param':        ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'apply(poke)'),
    'param_lambda': ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'apply(func(c: shared Cell) { poke(c) })'),
    'param_deep':   ('func apply(f: func(shared Cell) -> Void) { f(%s) }\nfunc outer(f: func(shared Cell) -> Void) { apply(f) }\n', 'outer(poke)'),
    'param_arg':    ('func apply(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }\n', 'apply(poke, %s)'),
    'param_global': ('func apply(f: func(shared Cell) -> Void) { f(%s) }\nval F: func(shared Cell) -> Void = poke\n', 'apply(F)'),
    'param_local':  ('func apply(f: func(shared Cell) -> Void) { f(%s) }\n', 'val f = poke\napply(f)'),
    'global':       ('val F: func(shared Cell) -> Void = poke\n', 'F(%s)'),
    'global_callee': ('val F: func(shared Cell) -> Void = poke\nfunc run() { F(%s) }\n', 'run()'),
    'list':         ('val L: [func(shared Cell) -> Void] = [poke]\n', 'L[0](%s)'),
    'list_callee':  ('val L: [func(shared Cell) -> Void] = [poke]\nfunc run() { for f in L { f(%s) } }\n', 'run()'),
    'renamed':      ('func apply(f: func(shared Cell) -> Void) { val c = %s\n f(c) }\n', 'apply(poke)'),
}

# How a function that starts a task on what it is given is called with `cell`.
GO = 'func go(h: Holder) {\n    val d = h.c\n    spawn("t") { %s return 0 }\n}\n'
STARTER = {
    'direct':       ('', 'go(Holder(%s))'),
    'val':          ('val F: func(Holder) -> Void = go\n', 'F(Holder(%s))'),
    'untyped':      ('val F = go\n', 'F(Holder(%s))'),
    'var':          ('var F: func(Holder) -> Void = go\n', 'val f = F\nf(Holder(%s))'),
    'local_copy':   ('val F: func(Holder) -> Void = go\n', 'val f = F\nf(Holder(%s))'),
    'local':        ('', 'val f = go\nf(Holder(%s))'),
    'list':         ('val L: [func(Holder) -> Void] = [go]\n', 'L[0](Holder(%s))'),
    'field':        ('object Hook { val f: func(Holder) -> Void }\nval H = Hook(go)\n', 'val f = H.f\nf(Holder(%s))'),
    'in_callee':    ('val F: func(Holder) -> Void = go\nfunc run(c: shared Cell) { F(Holder(c)) }\n', 'run(%s)'),
    'param':        ('func apply(f: func(Holder) -> Void, c: shared Cell) { f(Holder(c)) }\n', 'apply(go, %s)'),
    'param_global': ('val F: func(Holder) -> Void = go\nfunc apply(f: func(Holder) -> Void, c: shared Cell) { f(Holder(c)) }\n', 'apply(F, %s)'),
}


# Correct programs that the checked modes refuse, and why. A function value
# nothing names is taken to write what it is given, and a function that starts
# a task is taken to start it where it is named, so the call it is given to
# comes after that start. A call that is given a value with a handle in it is
# taken to use the object, whatever the blocks of the value do, and a task
# that is given a handle to keep is taken to write through it.
OVER = {
    'function.given.global.both_read', 'function.given.list.both_read', 'function.given.list_callee.both_read',
    'function.given.param_arg.both_read', 'function.held.param_lambda.both_read',
    'function.held.param_lambda.starts_other', 'function.held.param_lambda.starts_read',
    'function.starter.param.before', 'function.starter.param.both_read', 'function.starter.param.other',
    'function.starter.param_global.before', 'function.starter.param_global.both_read',
    'function.starter.param_global.other',
    'function.starter.field.before', 'function.starter.field.both_read',
    'function.starter.list.before', 'function.starter.list.both_read',
    'handle.behind.both_read',
    'ends.local.both_read', 'ends.temporary.both_read', 'ends.clear.both_read', 'ends.inner.both_read',
    'ends.callee.both_read', 'block.copy.push.starts_read', 'block.copy.closure.starts_read', 'block.copy.closure.starts_other',
} | {f'block.copy.{how}.{cell}' for how in ('argument', 'field', 'push', 'closure', 'returned', 'reduce')
     for cell in ('both_read', 'apart')
} | {f'block.drop.{how}.{cell}' for how in ('argument', 'nested', 'map', 'map_put', 'field_set', 'interface', 'closure', 'reduce')
     for cell in ('both_read', 'apart')}


# Races that are still accepted, each with its open issue. When one is refused
# the test fails: move it to the cells that are.
GAPS = {
    'function.given.result_of_param': (3699, program(READER % 'both(poke, get)', (
        'func both(f: func(shared Cell) -> Void, k: func() -> shared Cell) { f(k()) }\n'
        'func get() -> shared Cell { return g }\nfunc poke(c: shared Cell) { c.v += 1 }\n'))),
}


def put(pair, text):
    return tuple(p.replace('%s', text) for p in pair)


def functions():
    bad, good = {}, {}
    for how, pair in HELD.items():
        ext, call = put(pair, 'g.v += 1')
        bad[f'function.held.{how}.writes'] = program(READER % call, ext)
        ext, call = put(pair, 'println("{g.v}")')
        bad[f'function.held.{how}.reads'] = program(WRITER % call, ext)
        good[f'function.held.{how}.both_read'] = program(READER % call, ext)
        ext, call = put(pair, 'println("on")')
        good[f'function.held.{how}.apart'] = program('val c = shared Cell(0)\n' + WRITER.replace('a = g', 'a = c') % call, ext)
        ext, call = put(pair, 'g.v += 1')
        good[f'function.held.{how}.joined'] = program(READER % '' + '\n' + call, ext)
        ext, call = put(pair, 'spawn("t") { println("{look(g)}") return 0 }')
        bad[f'function.held.{how}.starts'] = program(call + '\nadd(g)', ext)
        good[f'function.held.{how}.starts_other'] = program('val b = shared Pot(0)\n' + call + '\npour(b)', ext)
        good[f'function.held.{how}.starts_read'] = program(call + '\nprintln("{look(g)}")', ext)
    # A function value nothing names reaches what the functions used as
    # values reach, and no more: `load` is none.
    hook = 'object Hook { val f: func(Int) -> Int }\nfunc load() { g.v = 4 }\nfunc dbl(x: Int) -> Int { return x * 2 }\n'
    asks = 'load()\nval h = Hook(%s)\n' + READER % 'val f = h.f\nprintln("{f(2)}")'
    good['function.unknown.apart'] = program(asks % 'dbl', hook)
    good['function.unknown.lambda_apart'] = program(asks % 'func(x: Int) -> Int { return x + 1 }', hook)
    bad['function.unknown.writes'] = program(asks % 'hit', hook + 'func hit(x: Int) -> Int {\n    g.v += x\n    return x\n}\n')
    bad['function.unknown.lambda_writes'] = program(asks % 'func(x: Int) -> Int {\n    g.v += x\n    return x\n}', hook)
    bad['function.unknown.reads'] = program('load()\nval h = Hook(hit)\n' + WRITER % 'val f = h.f\nprintln("{f(2)}")',
                                            hook + 'func hit(x: Int) -> Int { return g.v + x }\n')
    wr, rd = 'func poke(c: shared Cell) { c.v += 1 }\n', 'func poke(c: shared Cell) { println("{c.v}") }\n'
    for how, pair in GIVEN.items():
        ext, call = put(pair, 'g')
        bad[f'function.given.{how}.writes'] = program(READER % call, wr + ext)
        bad[f'function.given.{how}.reads'] = program(WRITER % call, rd + ext)
        good[f'function.given.{how}.both_read'] = program(READER % call, rd + ext)
        good[f'function.given.{how}.joined'] = program(READER % '' + '\n' + call, wr + ext)
        good[f'function.given.{how}.other'] = program('val b = shared Pot(0)\nval t = spawn("t") { pour(b) return 0 }\n' + call + '\nawait t', wr + ext)
    for how, pair in STARTER.items():
        ext, call = put(pair, 'cell')
        mk = 'val cell = shared Cell(0)\n'
        bad[f'function.starter.{how}.read'] = program(mk + call + '\nadd(cell)', GO % 'println("{look(d)}")' + ext)
        bad[f'function.starter.{how}.write'] = program(mk + call + '\nprintln("{look(cell)}")', GO % 'add(d)' + ext)
        good[f'function.starter.{how}.both_read'] = program(mk + call + '\nprintln("{look(cell)}")', GO % 'println("{look(d)}")' + ext)
        good[f'function.starter.{how}.before'] = program(mk + 'add(cell)\n' + call, GO % 'println("{look(d)}")' + ext)
        good[f'function.starter.{how}.other'] = program(mk + call + '\nval more = shared Pot(1)\npour(more)', GO % 'println("{look(d)}")' + ext)
    return bad, good


# Where a `drop` block runs on a value made with {}: `D` holds a handle and its
# block is the code under test. The block has run once the text is over.
DROPS = {
    'scope':      'if true {\n    val x = D(%s, 1)\n    println("in")\n}',
    'loop_scope': 'for i in range(2) {\n    val x = D(%s, 1)\n    println("in {i}")\n}',
    'temporary':  'D(%s, 1)',
    'argument':   'see(D(%s, 1))',
    'field_read': 'println("{D(%s, 1).n}")',
    'nested':     'if true {\n    val x = Outer(D(%s, 1), 2)\n    println("in {x.n}")\n}',
    'list':       'if true {\n    val x = [D(%s, 1)]\n    println("in {x.len()}")\n}',
    'map':        'if true {\n    var m = Map[Int, D]()\n    m.put(1, D(%s, 1))\n}',
    'assigned':   'var x = D(%s, 1)\nx = D(shared Cell(5), 1)',
    'optional':   'var x: D? = D(%s, 1)\nx = null',
    'element':    'var x = [D(%s, 1)]\nx[0] = D(shared Cell(5), 1)',
    'clear':      'var x = [D(%s, 1)]\nx.clear()',
    'set':        'var x = [D(%s, 1)]\nx.set(0, D(shared Cell(5), 1))',
    'remove':     'var x = [D(%s, 1)]\nx.remove(0)',
    'map_put':    'var m = Map[Int, D]()\nm.put(1, D(%s, 1))\nm.put(1, D(shared Cell(5), 1))',
    'field_set':  'var x = Outer(D(%s, 1), 2)\nx.d = D(shared Cell(5), 1)',
    'shared':     'if true {\n    val x = shared D(%s, 1)\n    println("in {x.n}")\n}',
    'heap':       'val x = heap D(%s, 1)\nfree x',
    'enum':       'if true {\n    val x = Slot.Has(D(%s, 1))\n    println("in")\n}',
    'interface':  'if true {\n    val x: Shape = D(%s, 1)\n    println("in {x.area()}")\n}',
    'tuple':      'if true {\n    val x = (D(%s, 1), 1)\n    println("in")\n}',
    'closure':    'if true {\n    val x = D(%s, 1)\n    val f = func() { println("{x.n}") }\n    f()\n}',
    'callee':     'make(%s)',
    'deep':       'deeper(%s)',
    'returned':   'if true {\n    val x = build(%s)\n    println("in {x.n}")\n}',
    'method':     'var r = R(1)\nr.make(%s)',
    'early':      'early(%s, true)',
    'defer':      'if true {\n    val x = D(%s, 1)\n    defer println("bye")\n    println("in {x.n}")\n}',
    'guard_set':  'val m = Mutex(D(%s, 1))\nif true {\n    val k = m.lock()\n    k.set(D(shared Cell(5), 1))\n}',
    'rw_set':     'val m = RWLock(D(%s, 1))\nif true {\n    val k = m.write()\n    k.set(D(shared Cell(5), 1))\n}',
    'reduce':     'val x = [1, 2].reduce(D(%s, 1), step)\nprintln("{x.n}")',
    'match':      'match Slot.Has(D(%s, 1)) {\n    Slot.Has(d) -> { println("has {d.n}") }\n    Slot.Empty -> { println("none") }\n}',
}

BLOCK_TYPES = '''interface Shape { readonly func area() -> Int }
object D impl Shape {
    val c: shared Cell
    val n: Int
    readonly func area() -> Int { return self.n }
    %s { %s }
}
object Outer {
    var d: D
    val n: Int
    init(d: D, n: Int) {
        self.d = d
        self.n = n
    }
}
enum Slot { Has(D), Empty }
func see(d: D) { println("see {d.n}") }
func step(d: D, k: Int) -> D { return D(shared Cell(k), k) }
func make(c: shared Cell) {
    val x = D(c, 1)
    println("make {x.n}")
}
func deeper(c: shared Cell) { make(c) }
func build(c: shared Cell) -> D {
    val x = D(c, 1)
    println("build {x.n}")
    return x
}
func early(c: shared Cell, b: Bool) {
    val x = D(c, 1)
    if b { return }
    println("late {x.n}")
}
object R {
    val n: Int
    func make(c: shared Cell) {
        val x = D(c, 1)
        println("make {x.n}")
    }
}
'''

# Where a `copy` block runs on `p`, made with the object under test.
COPIES = {
    'val':      'val q = p',
    'argument': 'println("{keep(p)}")',
    'field':    'val h = Outer(p, 2)',
    'element':  'val l = [p]',
    'push':     'var l: [D] = []\nl.push(p)',
    'read_out': 'val l = [p]\nval q = l[0]',
    'closure':  'val f = func() { println("{p.n}") }\nf()',
    'assigned': 'var q = D(shared Cell(3), 1)\nq = p',
    'optional': 'val q: D? = p',
    'payload':  'val q = Slot.Has(p)',
    'task':     'val t2 = spawn("t2") { return p.n }\nprintln("{await t2}")',
    'returned': 'val q = pass(p)',
    'copy':     'val q = p.copy()',
    'slice':    'val l = [p]\nval q = l[0..1]',
    'fill':     'val l = fill(3, p)\nprintln("{l.len()}")',
    'filter':   'val l = [p]\nval q = l.filter(yes)\nprintln("{q.len()}")',
    'reduce':   'val q = [1, 2].reduce(p, step)\nprintln("{q.n}")',
    'guard_set': 'val m = Mutex(D(shared Cell(5), 1))\nif true {\n    val k = m.lock()\n    k.set(p)\n}',
    'mutex':    'val m = Mutex(p)',
    'send':     'val h = Channel[D](1)\nh.send(p)',
}
COPY_HELP = 'func keep(d: D) -> Int {\n    val k = d\n    return k.n\n}\nfunc pass(d: D) -> D { return d }\nfunc yes(d: D) -> Bool { return true }\n'


# Where a task runs the block of `p`, or of a value it makes.
IN_TASK = {
    'captured':  'val t = spawn("t") { println("{p.n}") return 0 }',
    'local':     'val t = spawn("t") { val x = p println("{x.n}") return 0 }',
    'made':      'val t = spawn("t") { val x = D(cell, 1) println("{x.n}") return 0 }',
    'temporary': 'val t = spawn("t") { see(D(cell, 1)) return 0 }',
    'callee':    'val t = spawn("t") { make(cell) return 0 }',
    'list':      'val t = spawn("t") { var l = [p] l.clear() println("{l.len()}") return 0 }',
}


def blocks():
    bad, good = {}, {}
    mk = 'val cell = shared Cell(0)\n'
    start = 'val e = self.c spawn("t") { println("{look(e)}") }'
    beside = 'val t = spawn("t") { println("{look(cell)}") return 0 }\n'
    writer = 'val t = spawn("t") { add(cell) return 0 }\n'
    for kind, table in (('drop', DROPS), ('copy', COPIES)):
        for how, text in table.items():
            def types(code, kind=kind):
                return BLOCK_TYPES % (kind, code) + (COPY_HELP if kind == 'copy' else '')
            pre = 'val p = D(cell, 1)\n' if kind == 'copy' else ''
            run = text.replace('%s', 'cell')
            far = text.replace('%s', 'shared Cell(8)')
            n = f'block.{kind}.{how}'
            bad[f'{n}.starts'] = program(mk + pre + run + '\nadd(cell)', types(start))
            bad[f'{n}.writes'] = program(mk + pre + beside + run + '\nawait t', types('self.c.v += 1'))
            bad[f'{n}.reads'] = program(mk + pre + writer + run + '\nawait t', types('println("{self.c.v}")'))
            # The same with nothing but the block to find: the value is made
            # before the task starts. (`see(p)` lends it and ends nothing.)
            if kind == 'drop' and 'D(%s, 1)' in text and how not in ('temporary', 'field_read', 'argument'):
                pre, run = 'val p = D(cell, 1)\n', text.replace('D(%s, 1)', 'p')
                bad[f'{n}.writes_alone'] = program(mk + pre + beside + run + '\nawait t', types('self.c.v += 1'))
                bad[f'{n}.reads_alone'] = program(mk + pre + writer + run + '\nawait t', types('println("{self.c.v}")'))
            if kind == 'copy' or ('D(%s, 1)' in text and how not in ('temporary', 'field_read')):
                good[f'{n}.both_read'] = program(mk + pre + beside + run + '\nawait t', types('println("{self.c.v}")'))
                good[f'{n}.apart'] = program(mk + pre + writer + run + '\nawait t', types('println("over")'))
            if kind == 'drop':
                pre, run = '', text.replace('%s', 'cell')
            good[f'{n}.joined'] = program(mk + pre + beside + 'await t\n' + run, types('self.c.v += 1'))
            good[f'{n}.starts_read'] = program(mk + pre + run + '\nprintln("{look(cell)}")', types(start))
            good[f'{n}.starts_ended'] = program(mk + pre + run + '\nadd(cell)',
                                                types(start.replace('spawn', 'val t = spawn') + ' await t'))
            pot = 'val b = shared Pot(0)\n'
            good[f'{n}.starts_other'] = program(pot + mk + pre + run + '\npour(b)', types(start))
            if kind == 'drop':
                good[f'{n}.before'] = program(mk + 'add(cell)\n' + run, types(start))
            if '%s' in text:
                good[f'{n}.other_object'] = program(mk + beside + far + '\nawait t', types('self.c.v += 1'))
    # The task that runs the block, beside the object's own name.
    for how, text in IN_TASK.items():
        n = f'block.task.{how}'
        for kind in ('drop', 'copy') if how in ('local', 'list') else ('drop',):
            def types(code, kind=kind):
                return BLOCK_TYPES % (kind, code)
            mk = 'val cell = shared Cell(0)\nval p = D(cell, 1)\n'
            bad[f'{n}.{kind}_writes'] = program(mk + text + '\nprintln("{look(cell)}")\nawait t', types('self.c.v += 1'))
            bad[f'{n}.{kind}_reads'] = program(mk + text + '\nadd(cell)\nawait t', types('println("{self.c.v}")'))
            good[f'{n}.{kind}_joined'] = program(mk + text + '\nawait t\nadd(cell)', types('self.c.v += 1'))
            if how not in ('made', 'temporary', 'callee'):
                good[f'{n}.{kind}_both_read'] = program(mk + text + '\nprintln("{look(cell)}")\nawait t', types('println("{self.c.v}")'))
                good[f'{n}.{kind}_apart'] = program(mk + text + '\nadd(cell)\nawait t', types('println("over")'))
    # The value a task captured ends beside a task that task started.
    inner = ('val cell = shared Cell(0)\nval p = D(cell, 1)\nval o = spawn("o") {\n'
             '    val t = spawn("t") { println("{look(cell)}") return 0 }\n    %s\n    return await t\n}\nawait o')
    ends = 'if true { val q = p println("{q.n}") }'
    bad['block.inner.writes'] = program(inner % ends, BLOCK_TYPES % ('drop', 'self.c.v += 1'))
    good['block.inner.apart'] = program(inner % ends, BLOCK_TYPES % ('drop', 'println("over")'))
    good['block.inner.none'] = program(inner % 'println("on")', BLOCK_TYPES % ('drop', 'println("over")'))
    # Two tasks, one of which ends a value with an object of its own.
    two = ('val cell = shared Cell(0)\nval p = D(%s, 1)\nval t = spawn("t") { println("{look(cell)}") return 0 }\n'
           'val u = spawn("u") { println("{p.n}") return 0 }\nawait u\nawait t')
    bad['block.two_tasks.writes'] = program(two % 'cell', BLOCK_TYPES % ('drop', 'self.c.v += 1'))
    good['block.two_tasks.other_object'] = program(two % 'shared Cell(4)', BLOCK_TYPES % ('drop', 'self.c.v += 1'))
    # The value a task gives back ends with the name of its result.
    back = ('val cell = shared Cell(0)\nval p = D(cell, 1)\nval u = spawn("u") { return p }\n'
            'if true {\n    val r = await u\n    println("{r.n}")\n}\n%s')
    bad['block.result.starts'] = program(back % 'add(cell)', BLOCK_TYPES % ('drop', start))
    good['block.result.apart'] = program(back % 'add(cell)', BLOCK_TYPES % ('drop', 'println("over")'))
    # A value a turn of a parallel `for` makes for one expression.
    turn = 'var out = [0, 0, 0, 0]\nfor i in range(4) parallel { out[i] = fresh(i).n }\nprintln("{out[2]}")'
    good['block.turn.temporary'] = program(turn, BLOCK_TYPES % ('drop', 'self.c.v += 1')
                                           + 'func fresh(i: Int) -> D { return D(shared Cell(i), i) }\n')
    # The object of a global, in the block and by a name in the task.
    for how, code in (('field', 'self.c.v += 1'), ('global', 'g.v += 1')):
        text = 'val a = g\nval p = D(%s, 1)\nval t = spawn("t") { println("{look(a)}") return 0 }\nif true { val q = p println("{q.n}") }\nawait t'
        given = 'g' if how == 'field' else 'shared Cell(1)'
        bad[f'block.global.{how}.writes'] = program(text % given, BLOCK_TYPES % ('drop', code))
        good[f'block.global.{how}.both_read'] = program(text % given, BLOCK_TYPES % ('drop', 'println("{' + code[:-5] + '}")'))
    return bad, good


# A `shared` handle to an interface value: `h` is the handle and `Num` a type
# that implements the interface. LOW is another, which keeps its state in a
# Cell: with it in the program any method of the interface may write a Cell.
SHAPES = '''interface Tally {
    func up()
    readonly func now() -> Int
}
object Num impl Tally {
    var n: Int
    init() { self.n = 0 }
    func up() { for k in range(20000) { self.n += 1 } }
    readonly func now() -> Int { return self.n }
}
interface Other { func go() }
object Far impl Other {
    var n: Int
    init() { self.n = 0 }
    func go() { self.n += 1 }
}
object Keep { val h: shared Tally }
func fresh() -> shared Tally {
    var x: Tally = Num()
    return shared x.copy()
}
func same(h: shared Tally) -> shared Tally { return h }
func bump(h: shared Tally) { h.up() }
func show(h: shared Tally) { println("{h.now()}") }
'''
LOW = '''object Low impl Tally {
    val c: shared Cell
    init(c: shared Cell) { self.c = c }
    func up() { add(self.c) }
    readonly func now() -> Int { return look(self.c) }
}
'''
# How the task comes to `d`, a second name of `h`.
SECOND = {
    'name':    'val d = h',
    'field':   'val k = Keep(h)\nval d = k.h',
    'list':    'val l = [h]\nval d = l[0]',
    'call':    'val d = same(h)',
    'twice':   'val d0 = h\nval d = d0',
    'tuple':   'val (d, n) = (h, 1)',
    'var':     'var d1 = fresh()\nd1 = h\nval d = d1',
}
# The access beside the task: one that writes, one that reads.
NEAR = {
    'name':   ('h.up()', 'println("{h.now()}")'),
    'callee': ('bump(h)', 'show(h)'),
    'field':  ('Keep(h).h.up()', 'println("{Keep(h).h.now()}")'),
    'list':   ('val s = [h]\ns[0].up()', 'val s = [h]\nprintln("{s[0].now()}")'),
    'task':   ('val t2 = spawn("u") { h.up() return 0 }\nawait t2',
               'val t2 = spawn("u") { println("{h.now()}") return 0 }\nawait t2'),
}


def handles():
    bad, good = {}, {}
    mk = 'val h = fresh()\n'
    rd = 'val t = spawn("t") { println("{d.now()}") return 0 }\n'
    wr = 'val t = spawn("t") { d.up() return 0 }\n'
    for how, second in SECOND.items():
        for near, (up, now) in NEAR.items():
            n = f'handle.{how}.{near}'
            bad[f'{n}.writes'] = program(mk + second + '\n' + rd + up + '\nawait t', SHAPES)
            bad[f'{n}.reads'] = program(mk + second + '\n' + wr + now + '\nawait t', SHAPES)
            good[f'{n}.both_read'] = program(mk + second + '\n' + rd + now + '\nawait t', SHAPES)
            good[f'{n}.joined'] = program(mk + second + '\n' + rd + 'await t\n' + up, SHAPES)
        n = f'handle.{how}'
        good[f'{n}.other_type'] = program(mk + 'val c = shared Pot(0)\n' + second + '\n' + wr + 'pour(c)\nawait t', SHAPES)
        good[f'{n}.other_interface'] = program(mk + 'var x: Other = Far()\nval o = shared x.copy()\n' + second + '\n' + wr
                                               + 'o.go()\nawait t', SHAPES)
    # A handle to a Num is never a handle to a Tally: two objects.
    good['handle.implementor'] = program(mk + 'val d = h\nval k = shared Num()\n' + wr + 'k.up()\nawait t', SHAPES)
    # The object an implementor keeps; a function that starts the task.
    low = 'val c = shared Cell(0)\nvar y: Tally = Low(c)\nval h = shared y.copy()\nval d = h\n'
    bad['handle.behind.writes'] = program(low + rd + 'add(c)\nawait t', SHAPES + LOW)
    bad['handle.behind.reads'] = program(low + wr + 'println("{look(c)}")\nawait t', SHAPES + LOW)
    good['handle.behind.both_read'] = program(low + rd + 'println("{look(c)}")\nawait t', SHAPES + LOW)
    work = 'func work(k: Keep) {\n    val d = k.h\n    spawn("w") { println("{d.now()}") return 0 }\n}\n'
    bad['handle.starter.writes'] = program(mk + 'work(Keep(h))\nh.up()', SHAPES + work)
    good['handle.starter.both_read'] = program(mk + 'work(Keep(h))\nprintln("{h.now()}")', SHAPES + work)
    good['handle.new_object'] = program(mk + 'var x: Tally = Num()\nval d = shared x.copy()\n' + rd + 'h.up()\nawait t', SHAPES)
    return bad, good


# An object whose own method starts a task on what its own block writes: the
# code around names neither the task nor the object.
SERVICE = '''object Svc {
    val c: shared Cell
    init() { self.c = shared Cell(0) }
    func start() {
        val e = self.c
        spawn("k") { println("{look(e)}") }
    }
    drop { %s }
}
func make() -> Svc { return Svc() }
func begin(s: Svc) {
    val e = s.c
    spawn("k") { println("{look(e)}") }
}
//iron:borrow
func serve() {
    var s = Svc()
    s.start()
    println("on")
}
'''
SERVED = {
    'named':     'if true {\n    var s = Svc()\n    s.start()\n    println("on")\n}',
    'temporary': 'Svc().start()',
    'factory':   'if true {\n    var s = make()\n    s.start()\n    println("on")\n}',
    'given':     'if true {\n    val s = Svc()\n    begin(s)\n    println("on")\n}',
    'list':      'if true {\n    var l = [Svc()]\n    l[0].start()\n    println("on")\n}',
    'optional':  'var s: Svc? = Svc()\nif s != null { s.start() }\ns = null',
    'replaced':  'var s = Svc()\ns.start()\ns = Svc()',
    'shared':    'if true {\n    val s = shared Svc()\n    s.start()\n    println("on")\n}',
    'shared_temporary': '(shared Svc()).start()',
    'callee':    'serve()',
}

# Two implementors, one of which starts a task on the object in its block and
# one of which writes it, and an object that has both.
PARTS = '''interface Part { readonly func id() -> Int }
object Tail impl Part {
    val c: shared Cell
    init(c: shared Cell) { self.c = c }
    readonly func id() -> Int { return 1 }
    drop {
        val e = self.c
        spawn("t") { println("{look(e)}") }
    }
}
object Mark impl Part {
    val c: shared Cell
    init(c: shared Cell) { self.c = c }
    readonly func id() -> Int { return 2 }
    drop { add(self.c) }
}
object %s impl Part {
    val a: %s
    val b: %s
    init(c: shared Cell) {
        self.a = %s(c)
        self.b = %s(c)
    }
    readonly func id() -> Int { return 3 }
}
func pick(c: shared Cell, b: Bool) -> Part {
    if b { return Tail(c) }
    return Mark(c)
}
'''


def services():
    bad, good = {}, {}
    for how, text in SERVED.items():
        bad[f'service.{how}.writes'] = program(text, SERVICE % 'add(self.c)')
        good[f'service.{how}.apart'] = program(text, SERVICE % 'println("over")')
    # One value ends one object, or one closure: the blocks its type may
    # stand for are alternatives. Two values, or two rounds, are not.
    mk = 'val cell = shared Cell(0)\n'
    def pair(first, last, name='Both'):
        return PARTS % (name, first, last, first, last)
    alone = pair('Tail', 'Mark').replace('object Both impl Part', 'object Both')
    one = 'if true {\n    val p = %s\n    println("{p.id()}")\n}'
    good['alternatives.interface.one'] = program(mk + one % 'pick(cell, true)', alone)
    good['alternatives.interface.optional'] = program(
        mk + 'if true {\n    val p: Part? = pick(cell, true)\n    println("{p != null}")\n}', alone)
    # The fields of an object end from the last to the first.
    part = 'func part(c: shared Cell) -> Part { return Both(c) }\n'
    bad['alternatives.interface.both'] = program(mk + one % 'part(cell)', pair('Mark', 'Tail') + part)
    good['alternatives.interface.both_before'] = program(mk + one % 'part(cell)', pair('Tail', 'Mark') + part)
    bad['order.fields'] = program(mk + one % 'Both(cell)', pair('Mark', 'Tail'))
    good['order.fields_before'] = program(mk + one % 'Both(cell)', pair('Tail', 'Mark'))
    bad['order.elements'] = program(
        mk + 'if true {\n    val l = [Both(cell), Both(cell)]\n    println("{l.len()}")\n}', alone)
    bad['order.rounds'] = program(
        mk + 'for i in range(3) {\n    val p = Both(cell)\n    println("{p.id()}")\n}', alone)
    # The block of the object itself runs first, and what it leaves running
    # has what its fields end, though no one else ever names it.
    own = ('object Own {\n    val a: Mark\n    drop {\n        val e = self.a.c\n        %s\n    }\n}\n'
           'func eat(m: Mark) {\n    val o = Own(m)\n    println("{o.a.id()}")\n}\n')
    for how, text in {
        'named':     'if true {\n    val p = Own(Mark(%s))\n    println("{p.a.id()}")\n}',
        'temporary': 'println("{Own(Mark(%s)).a.id()}")',
        'list':      'if true {\n    val l = [Own(Mark(%s))]\n    println("{l.len()}")\n}',
        'optional':  'if true {\n    val o: Own? = Own(Mark(%s))\n    println("{o != null}")\n}',
        'shared':    'if true {\n    val o = shared Own(Mark(%s))\n    println("{o.a.id()}")\n}',
        'callee':    'eat(Mark(%s))',
    }.items():
        for whose, cell in (('new', 'shared Cell(0)'), ('given', 'cell')):
            bad[f'order.own.{how}.{whose}'] = program(
                mk + text % cell, alone + (own % 'spawn("o") { println("{look(e)}") }').replace('func eat', '//iron:borrow\nfunc eat'))
            good[f'order.own.{how}.{whose}_ended'] = program(
                mk + text % cell, alone + own % 'val t = spawn("o") { println("{look(e)}") }\n        await t')
    bad['alternatives.interface.rounds'] = program(
        mk + 'for i in range(4) {\n    val p = pick(cell, i % 2 == 0)\n    println("{p.id()}")\n}', alone)
    bad['alternatives.interface.two'] = program(
        mk + 'if true {\n    val q = pick(cell, false)\n    val p = pick(cell, true)\n    println("{p.id() + q.id()}")\n}', alone)
    # A task that ends a value whose block leaves another is not over when it
    # is awaited; one whose block awaits its own is.
    leaves = {
        'captured':  ('val a = Tail(cell)\n', 'println("{a.id()}")'),
        'local':     ('', 'val a = Tail(cell)\n    println("{a.id()}")'),
        'temporary': ('', 'println("{Tail(cell).id()}")'),
        'clear':     ('', 'var l = [Tail(cell)]\n    l.clear()'),
        'inner':     ('', 'val u = spawn("u") {\n        val a = Tail(cell)\n        println("{a.id()}")\n        return 0\n    }\n    await u'),
        'callee':    ('', 'ends(cell)'),
    }
    joins = alone.replace('spawn("t") { println("{look(e)}") }', 'val t = spawn("t") { println("{look(e)}") }\n        await t')
    ends = 'func ends(c: shared Cell) {\n    val a = Tail(c)\n    println("{a.id()}")\n}\n'
    for how, (made, text) in leaves.items():
        body = mk + made + 'val t = spawn("o") {\n    ' + text + '\n    return 0\n}\nawait t\n'
        if how == 'captured':
            body = mk + 'if true {\n' + made + 'val t = spawn("o") {\n    ' + text + '\n    return 0\n}\nawait t\nadd(cell)\n}\n'
            bad[f'ends.{how}.writes'] = program(body, alone + ends)
            good[f'ends.{how}.joined'] = program(body, joins + ends)
            continue
        bad[f'ends.{how}.writes'] = program(body + 'add(cell)', alone + ends)
        good[f'ends.{how}.both_read'] = program(body + 'println("{look(cell)}")', alone + ends)
        good[f'ends.{how}.joined'] = program(body + 'add(cell)', joins + ends)
    # A block that does nothing itself but make a value whose block does.
    deep = ('object Q {\n    val n: Int\n    drop { %s }\n}\nobject A {\n    val n: Int\n    drop { %s }\n}\n'
            'func quiet(n: Int) {\n    val q = Q(n)\n    println("{q.n}")\n}\n')
    for how, text in {'local': 'val q = Q(self.n)\n        println("{q.n}")', 'temporary': 'println("{Q(self.n).n}")',
                      'clear': 'var l = [Q(self.n)]\n        l.clear()', 'callee': 'quiet(self.n)'}.items():
        body = 'if true {\n    val a = A(1)\n    println("{a.n}")\n}\n'
        bad[f'deep.{how}.starts'] = program(body + 'add(g)', deep % ('spawn("z") { println("{look(g)}") }', text))
        good[f'deep.{how}.both_read'] = program(body + 'println("{look(g)}")', deep % ('spawn("z") { println("{look(g)}") }', text))
        good[f'deep.{how}.none'] = program(READER % body, deep % ('println("over")', text))
        bad[f'deep.{how}.writes'] = program(READER % body, deep % ('g.v += 1', text))
    # Two temporaries of one expression: the copied ones end in the order they
    # were made, the `nocopy` ones after them and from the last to the first.
    nc = ('nocopy object NM { val x: Mark }\nnocopy object NT { val x: Tail }\n'
          'func two(a: %s, b: %s) -> Int { return a.x.id() + b.x.id() }\nobject CM { val x: Mark }\nobject CT { val x: Tail }\n')
    m, t = 'M(Mark(cell))', 'T(Tail(cell))'
    for first, last, races in (('N' + m, 'N' + t, True), ('N' + t, 'N' + m, False), ('C' + t, 'C' + m, True),
                               ('C' + m, 'C' + t, False), ('N' + m, 'C' + t, True), ('N' + t, 'C' + m, False),
                               ('C' + t, 'N' + m, True), ('C' + m, 'N' + t, False)):
        n = f'order.temporaries.{first[:2]}_{last[:2]}'
        (bad if races else good)[n] = program(mk + f'println("{{two({first}, {last})}}")', alone + nc % (first[:2], last[:2]))
    # One made from another, which is made before it.
    nest = ('nocopy object In { val x: %s }\nnocopy object Out { val x: %s val n: Int }\n'
            'func num(a: In) -> Int { return a.x.id() }\nfunc out(a: Out) -> Int { return a.x.id() + a.n }\n')
    # `=` computes the value before the index of its target, `+=` after it.
    for inner, outer, races in (('Mark', 'Tail', True), ('Tail', 'Mark', False)):
        (bad if races else good)[f'order.nested.{inner}_{outer}'] = program(
            mk + f'println("{{out(Out({outer}(cell), num(In({inner}(cell)))))}}")', alone + nest % (inner, outer))
        text = mk + f'var l = [1, 2, 3, 4]\nl[{inner}(cell).id()] %s {outer}(cell).id()\nprintln("{{l[1]}}")'
        (bad if races else good)[f'order.assigned.{inner}_{outer}'] = program(text % '=', alone)
        (good if races else bad)[f'order.compound.{inner}_{outer}'] = program(text % '+=', alone)
    call = 'if true {\n    val f = %s\n    println("{f()}")\n}'
    both = 'func hold(c: shared Cell) -> func() -> Int {\n    val a = Tail(c)\n    val b = Mark(c)\n    return func() -> Int { return a.id() + b.id() }\n}\n'
    bad['alternatives.closure.both'] = program(mk + call % 'hold(cell)', alone + both)
    # What no closure captured is ended by no function value.
    good['alternatives.closure.none'] = program(
        mk + 'val t = spawn("t") { println("{look(cell)}") return 0 }\n' + call % 'hold()' + '\nawait t',
        alone + 'func hold() -> func() -> Int { return func() -> Int { return 4 } }\n')
    # A function no name leads to, which has the object from another function.
    asks = ('func get() -> shared Cell { return g }\nobject Hook { val f: func() -> Void }\nfunc load() { g.v = 4 }\n')
    text = 'load()\nval h = Hook(func() {\n    val c = get()\n    %s\n})\n'
    run = 'val f = h.f\nf()'
    bad['function.unknown.getter_writes'] = program(text % 'c.v += 1' + READER % run, asks)
    bad['function.unknown.getter_reads'] = program(text % 'println("{c.v}")' + WRITER % run, asks)
    return bad, good


def cells_of():
    bad, good = {}, {}
    for part in (functions, blocks, handles, services):
        b, g = part()
        bad.update(b)
        good.update(g)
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
             [('over' if n in OVER else 'accept', n, p) for n, p in good.items()] +
             [('gap', n, p) for n, (_, p) in GAPS.items()])
    cells = [c for c in cells if a.k in f'{c[0]}.{c[1]}']
    tmp = a.keep or tempfile.mkdtemp(prefix='unnamed_route_')
    os.makedirs(tmp, exist_ok=True)
    jobs = []
    for want, name, text in cells:
        path = os.path.join(tmp, f'{want}.{name}.iron')
        with open(path, 'w') as f:
            f.write(text)
        for mode in ('', 'on', 'strict'):
            jobs.append((want, name, path, mode))

    def one(j):
        want, name, path, mode = j
        rc, codes, text = check(ironc, path, mode)
        ok = (rc == 0) if want in ('accept', 'gap') else (rc != 0 and set(codes) <= {'E0379', 'E0380'})
        n = sum(l.startswith('error[') for l in text.split('\n'))
        return ok, want, name, mode or 'marked', codes, n, text
    wrong = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(one, jobs))
    for ok, want, name, mode, codes, n, text in res:
        if a.list:
            print('ok  ' if ok else 'FAIL', want, name, mode, ','.join(codes) or 'accepted', n)
        elif not ok:
            print(f'FAIL {want} {name} [{mode}]: {",".join(codes) or "accepted"}' +
                  (f' (#{GAPS[name][0]} is fixed?)' if want == 'gap' else ''))
        wrong += not ok
    print(f'unnamed_route_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        import shutil
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
