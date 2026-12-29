#!/usr/bin/env python3
"""Ways a `shared` handle reaches a task, by ways the task is started (#2553).

The thread rule (manual 6.9.8) follows a handle by the name of its binding.
A handle that comes out of a call, a field, a list element, a tuple, a
channel, an assigned `var` or an earlier turn of a loop holds an object the
name does not tell, and the starter that goes on using that object under its
own name races with the task. Every cell here is such a program and must be
E0379 in a function marked `//iron:borrow`, and with `--borrow-check=on` and
`strict`. The neighbours are the same programs with nothing to race on, and
must pass.

    handle_route_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [-k TEXT]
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
    func bump() { self.v += 1 }
    readonly func peek() -> Int { return self.v }
}
object Holder {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
    readonly func cell() -> shared Cell { return self.c }
}
object Deep {
    var h: Holder
    init(h: Holder) { self.h = h }
}
enum Slot { Has(shared Cell), Empty }
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s = s + c.v }
    return s
}
func same(c: shared Cell) -> shared Cell { return c }
func fresh() -> shared Cell { return shared Cell(1) }
func set(var d: shared Cell, c: shared Cell) { d = c }
'''

# name: (before the start, the binding the task uses, after the start)
# `cell` is the starter's object. The text runs in `main`.
ROUTES = {
    'copy':          ('val d = cell', 'd'),
    'call':          ('val d = same(cell)', 'd'),
    'method':        ('val h = Holder(cell)\nval d = h.cell()', 'd'),
    'field':         ('val h = Holder(cell)\nval d = h.c', 'd'),
    'deep_field':    ('val h = Deep(Holder(cell))\nval d = h.h.c', 'd'),
    'element':       ('val l = [cell]\nval d = l[0]', 'd'),
    'tuple_part':    ('val p = (cell, 1)\nval (d, n) = p', 'd'),
    'weak':          ('val w = cell.weak()\nval d = w.shared()\nif d == null { return }', 'd'),
    'channel':       ('val ch = Channel[shared Cell](1)\nch.send(same(cell))\nval d = ch.recv()', 'd'),
    'channel_name':  ('val ch = Channel[shared Cell](1)\nch.send(cell)\nval d = ch.recv()', 'd'),
    'map':           ('var m = Map[Int, shared Cell]()\nm.put(1, cell)\nval d = m.get(1)\nif d == null { return }', 'd'),
    'optional':      ('val d: shared Cell? = cell\nif d == null { return }', 'd'),
    'copy_of_call':  ('val e = same(cell)\nval d = e', 'd'),
    'copy_of_field': ('val h = Holder(cell)\nval e = h.c\nval f = e\nval d = f', 'd'),
    'var_init':      ('var d = same(cell)', 'd'),
    'var_assigned':  ('var d = shared Cell(9)\nd = cell', 'd'),
    'var_call':      ('var d = shared Cell(9)\nd = same(cell)', 'd'),
    'var_field':     ('val h = Holder(cell)\nvar d = shared Cell(9)\nd = h.c', 'd'),
    'var_some_path': ('var d = shared Cell(9)\nif cell.v == 0 { d = cell }', 'd'),
    'var_copied':    ('var e = shared Cell(9)\ne = cell\nval d = e', 'd'),
    'var_argument':  ('var d = shared Cell(9)\nset(d, cell)', 'd'),
    'var_in_lambda': ('var d = shared Cell(9)\nval put = func() { d = cell }\nput()', 'd'),
}

# How the task is started with `{d}`. The starter's writes follow.
STARTS = {
    'spawn':         'spawn("t") { println("task {look({d})}") return 0 }',
    'spawn_handle':  'val t = spawn("t") { println("task {look({d})}") return 0 }',
    'field_read':    'spawn("t") { var s = 0 for k in range(20000) { s += {d}.v } return s }',
    'readonly':      'spawn("t") { var s = 0 for k in range(20000) { s += {d}.peek() } return s }',
    'task_copies':   'spawn("t") { val q = {d} println("task {look(q)}") return 0 }',
    'nested_task':   'spawn("t") { spawn("u") { println("task {look({d})}") return 0 } return 0 }',
    'lambda':        'val go = func() { spawn("t") { println("task {look({d})}") return 0 } }\ngo()',
    'lambda_param':  'val go = func(q: shared Cell) { spawn("t") { println("task {look(q)}") return 0 } }\ngo({d})',
    'send':          'val out = Channel[shared Cell](1)\n'
                     'spawn("t") { val q = out.recv() println("task {look(q)}") return 0 }\nout.send({d})',
}

# The same with the task writing and the starter reading.
WRITER = 'spawn("t") { for k in range(20000) { {d}.bump() } return 0 }'

# Where the statements of the starter stand.
def in_body(text):
    return text

def in_block(text):
    return 'if cell.v == 0 {\n' + text + '\n}'

def indent(text, by='    '):
    return '\n'.join(by + l if l else l for l in text.split('\n'))

def program(body, decls='', cell='val cell = shared Cell(0)'):
    return (PRELUDE + decls + '//iron:borrow\nfunc main() {\n' + indent(cell + '\n' + body) + '\n}\n')

WRITES = 'for k in range(20000) { cell.bump() }\nprintln("{cell.v}")'
READS = 'var s = 0\nfor k in range(20000) { s += cell.v }\nprintln("{s}")'


def rejected():
    out = {}
    for rn, (before, d) in ROUTES.items():
        for sn, start in STARTS.items():
            s = before + '\n' + start.replace('{d}', d)
            out[f'{rn}.{sn}.body'] = program(s + '\n' + WRITES)
            out[f'{rn}.{sn}.block'] = program(in_block(s) + '\n' + WRITES)
        s = before + '\n' + WRITER.replace('{d}', d)
        out[f'{rn}.task_writes.body'] = program(s + '\n' + READS)
        out[f'{rn}.task_writes.block'] = program(in_block(s) + '\n' + READS)
        # The task holds the object under both names and the starter reads
        # it through the one the task only reads.
        s = before + '\nval both = spawn("t") { for k in range(20000) { cell.bump() } return ' + d + '.v }'
        out[f'{rn}.both_names.body'] = program(
            s + f'\nvar s = 0\nfor k in range(20000) {{ s += {d}.v }}\nprintln("{{s}}")')

    task = 'spawn("t") { println("task {look({d})}") return 0 }'
    t = lambda d: task.replace('{d}', d)
    # Bindings a statement makes.
    out['loop_variable'] = program('for x in [cell] { ' + t('x') + ' }\n' + WRITES)
    out['match_arm'] = program('val s = Slot.Has(cell)\nmatch s {\n    Slot.Has(x) -> { ' + t('x') +
                               ' }\n    Slot.Empty -> {}\n}\n' + WRITES)
    # An outer `var` keeps the object of the turn before (#2556).
    turn = 'for i in range(2) {\n    val cell = shared Cell(0)\n%s\n}'
    for name, keep, use in [
            ('var', 'last = cell', 'last.bump()'),
            ('var_of_copy', 'val e = cell\n    last = e', 'last.bump()'),
            ('var_reader', 'last = cell', 'println("{last.v}")')]:
        st = WRITER.replace('{d}', 'cell') if name == 'var_reader' else t('cell')
        out[f'turn.{name}'] = program(
            'var last = shared Cell(0)\n' + turn % (f'    for k in range(20000) {{ {use} }}\n    {st}\n    {keep}'),
            cell='')
    out['turn.two_back'] = program(
        'var last = shared Cell(0)\nvar older = shared Cell(0)\n' + turn.replace('range(2)', 'range(3)') % (
            '    for k in range(20000) { older.bump() }\n    ' + t('cell') +
            '\n    older = last\n    last = cell'), cell='')
    out['turn.list'] = program(
        'var kept: [shared Cell] = []\n' + turn % (
            '    if i > 0 { for k in range(20000) { kept[0].bump() } }\n    ' + t('cell') +
            '\n    kept.push(cell)'), cell='')

    # A function that gives a task what it reads out of what it is given (#2555).
    bodies = {
        'field':    ('h: Holder', 'val c = h.c\n' + t('c'), 'Holder(cell)'),
        'field_in_task': ('h: shared Holder', t('h.c'), 'shared Holder(cell)'),
        'element':  ('l: [shared Cell]', 'val c = l[0]\n' + t('c'), '[cell]'),
        'deep':     ('h: Deep', 'val c = h.h.c\n' + t('c'), 'Deep(Holder(cell))'),
        'method':   ('h: Holder', 'val c = h.cell()\n' + t('c'), 'Holder(cell)'),
        'call':     ('c: shared Cell', 'val d = same(c)\n' + t('d'), 'cell'),
        'var':      ('h: Holder', 'var c = shared Cell(0)\nc = h.c\n' + t('c'), 'Holder(cell)'),
        'tuple':    ('p: (shared Cell, Int)', 'val (c, n) = p\n' + t('c'), '(cell, 1)'),
        'loop':     ('l: [shared Cell]', 'for x in l { ' + t('x') + ' }', '[cell]'),
        'match':    ('s: Slot', 'match s {\n    Slot.Has(x) -> { ' + t('x') + ' }\n    Slot.Empty -> {}\n}',
                     'Slot.Has(cell)'),
        'lambda':   ('c: shared Cell', 'val f = func(d: shared Cell) { ' + t('d') + ' }\nf(c)', 'cell'),
        'lambda_field': ('h: Holder', 'val f = func(d: shared Cell) { ' + t('d') + ' }\nf(h.c)',
                         'Holder(cell)'),
        'lambda_handed': ('c: shared Cell', 'apply(func(d: shared Cell) { ' + t('d') + ' }, c)', 'cell'),
        'lambda_captures': ('h: Holder', 'val f = func() { val c = h.c ' + t('c') + ' }\nf()', 'Holder(cell)'),
    }
    apply = 'func apply(f: func(shared Cell) -> Void, c: shared Cell) { f(c) }\n'
    for name, (param, body, arg) in bodies.items():
        go = f'func go({param}) {{\n{indent(body)}\n}}\n'
        pn = param.split(':')[0]
        relay = f'func relay({param}) {{ go({pn}) }}\n'
        out[f'callee.{name}.inline'] = program(f'go({arg})\n' + WRITES, apply + go)
        out[f'callee.{name}.named'] = program(f'val a = {arg}\ngo(a)\n' + WRITES, apply + go)
        out[f'callee.{name}.relay'] = program(f'val a = {arg}\nrelay(a)\n' + WRITES, apply + go + relay)
    sys_ = ('object Sys {{\n    {kind} c: shared Cell\n    init(c: shared Cell) {{ self.c = c }}\n'
            '    func go() {{\n{body}\n    }}\n}}\n')
    for kind in ('val', 'var'):
        for name, body in [('local', 'val c = self.c\n' + t('c')),
                           ('lambda', 'val f = func(d: shared Cell) { ' + t('d') + ' }\nf(self.c)')]:
            d = sys_.format(kind=kind, body=indent(body, ' ' * 8))
            out[f'self.{kind}.{name}'] = program('var s = Sys(cell)\ns.go()\n' + WRITES, d)
            out[f'self.{kind}.{name}.shared'] = program('val s = shared Sys(cell)\ns.go()\n' + WRITES, d)
            out[f'self.{kind}.{name}.through'] = program(
                'var s = Sys(cell)\ns.go()\nfor k in range(20000) { s.c.v += 1 }\nprintln("{s.c.v}")', d)
    # The handle of the task is the result, and nothing awaits it in time.
    start = 'func start(h: Holder) -> Task[Int] {\n    val c = h.c\n    val t = spawn("t") { return look(c) }\n    return t.take()\n}\n'
    out['callee.returned.late'] = program('val h = Holder(cell)\nval t = start(h)\n' + WRITES + '\nprintln("{await t}")', start)
    out['callee.returned.some_path'] = program(
        'val h = Holder(cell)\nval t = start(h)\nif h.c.v > 5 { println("{await t}") }\n' + WRITES, start)
    # A lambda another function made (#2557, the first form).
    make = ('func make() -> func(shared Cell) -> Void {\n    return func(c: shared Cell) { ' + t('c') + ' }\n}\n')
    out['made.local'] = program('val f = make()\nf(cell)\n' + WRITES, make)
    out['made.direct'] = program('make()(cell)\n' + WRITES, make)
    out['made.field'] = program(
        'val b = Box1(make())\nb.f(cell)\n' + WRITES,
        make + 'object Box1 {\n    val f: func(shared Cell) -> Void\n'
        '    init(f: func(shared Cell) -> Void) { self.f = f }\n}\n')
    return out


def accepted():
    out = {}
    aw = 'val t = spawn("t") { println("task {look({d})}") return 0 }\nval r = await t'
    for rn, (before, d) in ROUTES.items():
        s = before + '\n' + aw.replace('{d}', d)
        out[f'{rn}.awaited'] = program(s + '\n' + WRITES)
        # Both only read.
        s = before + '\nspawn("t") { var s = 0 for k in range(2000) { s += ' + d + '.v } return s }'
        # (A captured optional handle is refused although both only read:
        # an older false refusal, listed on #2085.)
        if rn != 'optional':
            out[f'{rn}.readers'] = program(s + '\nprintln("{cell.v}")')
        # The starter writes an object nothing else holds.
        out[f'{rn}.other'] = program('val mine = shared Cell(5)\n' + s + '\nmine.bump()\nprintln("{mine.v}")')
        # The writes come first.
        out[f'{rn}.before'] = program(WRITES + '\n' + s)
    t = 'spawn("t") { println("task {look({d})}") return 0 }'
    out['var_moved_on'] = program('var d = cell\nd = shared Cell(3)\n' + t.replace('{d}', 'd') + '\n' + WRITES)
    out['starter_moved_on'] = program(
        'var mine = cell\n' + t.replace('{d}', 'cell') + '\nmine = shared Cell(3)\nmine.bump()\nprintln("{mine.v}")')
    out['turn.awaited'] = program(
        'var last = shared Cell(0)\nfor i in range(2) {\n    val cell = shared Cell(0)\n    last.bump()\n    ' +
        aw.replace('{d}', 'cell') + '\n    last = cell\n}\nprintln("{last.v}")', cell='')
    out['turn.fresh'] = program(
        'for i in range(3) {\n    val cell = shared Cell(i)\n    cell.bump()\n    ' + t.replace('{d}', 'cell') + '\n}',
        cell='')
    go_aw = 'func go(h: Holder) {\n    val c = h.c\n' + indent(aw.replace('{d}', 'c')) + '\n}\n'
    out['callee.awaited'] = program('val h = Holder(cell)\ngo(h)\n' + WRITES, go_aw)
    self_aw = ('object Sys {\n    val c: shared Cell\n    init(c: shared Cell) { self.c = c }\n    func go() {\n'
               '        val c = self.c\n' + indent(aw.replace('{d}', 'c'), ' ' * 8) + '\n    }\n}\n')
    out['self.awaited'] = program('var s = Sys(cell)\ns.go()\n' + WRITES, self_aw)
    go = 'func go(h: Holder) {\n    val c = h.c\n    ' + t.replace('{d}', 'c') + '\n}\n'
    # The handle of the task is the result, and the caller awaits it.
    for name, how in [('val', 'val t = {s}\nreturn t.take()'), ('var', 'var t = {s}\nreturn t.take()')]:
        body = 'val c = h.c\n' + how.replace('{s}', 'spawn("t") { return look(c) }')
        start = 'func start(h: Holder) -> Task[Int] {\n' + indent(body) + '\n}\n'
        out[f'callee.returned.{name}'] = program('val h = Holder(cell)\nval t = start(h)\nprintln("{await t}")\n' + WRITES, start)
    out['callee.not_used_after'] = program(WRITES + '\nval h = Holder(cell)\ngo(h)', go)
    out['callee.number'] = program('val h = Holder(cell)\ngo(h)\n' + WRITES,
                                   'func go(h: Holder) {\n    val n = h.c.v\n    spawn("t") { return n + 1 }\n}\n')
    return out


def pairs():
    """Correct programs of the shapes a real one has (a service with its own
    state, a lock handed to a worker, a signal waited for), each beside the
    same program with a race in it: (rejected, accepted)."""
    bad, good = {}, {}
    svc = ('object Svc {\n    val c: shared Cell\n    init(c: shared Cell) { self.c = c }\n'
           '    func start() {\n        val c = self.c\n        spawn("t") { for k in range(2000) { c.v += 1 } return 0 }\n    }\n'
           '    func hand() -> shared Cell { return self.c }\n'
           '    readonly func count() -> Int { return self.c.v }\n}\n')
    good['service.two'] = program('var a = Svc(shared Cell(0))\na.start()\nvar b = Svc(shared Cell(0))\nb.start()', svc)
    good['service.made_first'] = program('var a = Svc(shared Cell(0))\nvar b = Svc(shared Cell(0))\na.start()\nb.start()', svc)
    good['fresh_argument'] = program('val h = Holder(cell)\nval d = h.c\nspawn("t") { println("task {look(d)}") return 0 }\n'
                                     'val k = Holder(shared Cell(2))\nprintln("{look(shared Cell(3))}")')
    bad['named_argument'] = program('val h = Holder(cell)\nval d = h.c\nspawn("t") { println("task {look(d)}") return 0 }\ncell.bump()\nprintln("{look(cell)}")')
    good['service.per_turn'] = program('for i in range(3) {\n    var a = Svc(shared Cell(i))\n    a.start()\n}', svc)
    good['service.beside_cell'] = program('var a = Svc(shared Cell(0))\na.start()\n' + WRITES, svc)
    bad['service.twice'] = program('var a = Svc(shared Cell(0))\na.start()\na.start()', svc)
    bad['service.started_each_turn'] = program('var a = Svc(shared Cell(0))\nfor i in range(3) { a.start() }', svc)
    bad['service.one_cell'] = program('var a = Svc(cell)\nvar b = Svc(cell)\na.start()\nb.start()', svc)
    bad['service.copied'] = program('var a = Svc(shared Cell(0))\nvar b = a\na.start()\nb.start()', svc)
    bad['service.of_other'] = program('var a = Svc(shared Cell(0))\nvar b = Svc(a.hand())\na.start()\nb.start()', svc)
    bad['service.handed'] = program('var a = Svc(shared Cell(0))\nval d = a.hand()\na.start()\nd.v += 1', svc)
    bad['service.read'] = program('var a = Svc(shared Cell(0))\na.start()\nprintln("{a.count()}")', svc)
    bad['service.turn_of_outer'] = program('for i in range(3) {\n    var a = Svc(cell)\n    a.start()\n}', svc)
    # A lock the callee is given.
    go = 'func go(m: shared Mutex[shared Cell]) {\n    spawn("t") { for k in range(2000) { m.lock().get().v += 1 } return 0 }\n}\n'
    lock = 'for k in range(2000) { m.lock().get().v += 1 }'
    good['lock.given'] = program('val m = shared Mutex(shared Cell(0))\ngo(m)\n' + lock, go)
    good['lock.two_workers'] = program('val m = shared Mutex(shared Cell(0))\ngo(m)\ngo(m)\n' + lock, go)
    good['lock.each_turn'] = program('val m = shared Mutex(shared Cell(0))\nfor i in range(3) { go(m) }', go)
    good['lock.relay'] = program('val m = shared Mutex(shared Cell(0))\nrelay(m)\n' + lock,
                                 go + 'func relay(m: shared Mutex[shared Cell]) { go(m) }\n')
    good['lock.global'] = program('go()\nfor k in range(2000) { G.lock().get().v += 1 }',
                                  'val G: Mutex[shared Cell] = Mutex(shared Cell(0))\n'
                                  'func go() {\n    spawn("t") { for k in range(2000) { G.lock().get().v += 1 } return 0 }\n}\n')
    bad['lock.outside'] = program('val m = shared Mutex(cell)\ngo(m)\n' + WRITES, go)
    bad['lock.other_lock'] = program('val m = shared Mutex(cell)\nval n = shared Mutex(cell)\ngo(n)\n' + lock, go)
    bad['lock.other_each_turn'] = program('for i in range(3) {\n    val m = shared Mutex(cell)\n    go(m)\n}', go)
    bad['lock.of_callee'] = program(
        'go(cell)\n' + WRITES,
        'func go(c: shared Cell) {\n    val m = shared Mutex(c)\n    spawn("t") { for k in range(2000) { m.lock().get().v += 1 } return 0 }\n}\n')
    bad['lock.around_what_it_holds'] = program(
        'val m = shared Mutex(shared Cell(0))\ngo(m)\n' + lock,
        'func go(m: shared Mutex[shared Cell]) {\n    val c = m.lock().get()\n    val n = shared Mutex(c)\n'
        '    spawn("t") { for k in range(2000) { n.lock().get().v += 1 } return 0 }\n}\n')
    bad['lock.let_go'] = program(
        'val m = shared Mutex(shared Cell(0))\ngo(m)\n' + lock,
        'func go(m: shared Mutex[shared Cell]) {\n    val c = m.lock().get()\n    spawn("t") { for k in range(2000) { c.v += 1 } return 0 }\n}\n')
    # A signal the callee waits for.
    sig = ('func go(h: Holder) {{\n    val d = h.c\n    val ch = Channel[Int](1)\n    spawn("t") {{ {task} return 0 }}\n'
           '    {wait}\n}}\n')
    for name, task, wait, ok in [
            ('waited', 'd.v = 4 ch.send(1)', 'println("{ch.recv()}")', True),
            ('not_waited', 'd.v = 4 ch.send(1)', 'println("on")', False),
            ('some_path', 'd.v = 4 ch.send(1)', 'if h.c.v > 100 { println("{ch.recv()}") }', False),
            ('early', 'ch.send(1) for k in range(2000) { d.v += 1 }', 'println("{ch.recv()}")', False)]:
        # (The callee itself reads `h.c` in the third, before the wait.)
        if name == 'some_path':
            wait = 'if n > 100 { println("{ch.recv()}") }'
        text = program('val h = Holder(cell)\ngo(h' + (', 1' if name == 'some_path' else '') + ')\n' + WRITES,
                       sig.format(task=task, wait=wait).replace('(h: Holder)', '(h: Holder, n: Int)' if name == 'some_path' else '(h: Holder)'))
        (good if ok else bad)[f'signal.{name}'] = text
    # A function bound to a name.
    start = 'func go(h: Holder) {\n    val d = h.c\n    spawn("t") { println("task {look(d)}") return 0 }\n}\n'
    apply = 'func apply(f: func(Holder) -> Void, h: Holder) { f(h) }\n'
    good['bound.called_last'] = program('val f = go\nf(Holder(cell))', start)
    bad['bound.called_first'] = program('val f = go\nf(Holder(cell))\n' + WRITES, start)
    bad['bound.again'] = program('val f = go\nval g = f\ng(Holder(cell))\n' + WRITES, start)
    bad['bound.handed_on'] = program('val f = go\napply(f, Holder(cell))\n' + WRITES, start + apply)
    # The function a field holds runs in the code that calls it.
    fld = 'object Run {\n    val f: func() -> Void\n}\n'
    t = 'spawn("t") { println("task {look(cell)}") return 0 }\n'
    bad['field_function.writes'] = program('val b = Run(func() { for k in range(2000) { cell.v += 1 } })\n' + t + 'b.f()', fld)
    good['field_function.before'] = program('val b = Run(func() { for k in range(2000) { cell.v += 1 } })\nb.f()\n' + t, fld)
    good['field_function.other'] = program('val b = Run(func() { println("on") })\n' + t + 'b.f()', fld)
    # One field each, one of them given to a `var` parameter.
    two = 'object Two {\n    var a: Int\n    var b: Int\n    init(a: Int, b: Int) { self.a = a self.b = b }\n}\nobject HTwo { val c: shared Two }\nfunc inc(var n: Int) { n += 1 }\n'
    body = 'val two = shared Two(0, 0)\nval h = HTwo(two)\nval d = h.c\nspawn("t") { d.a += 1 return 0 }\n'
    good['var_field.other'] = program(body + 'inc(two.b)', two)
    bad['var_field.same'] = program(body + 'inc(two.a)', two)
    # A map and a set behind a handle.
    for name, ty, put, size in [('map', 'Map[Int, Int]', '.put(k, 1)', '.len()'), ('set', 'Set[Int]', '.add(k)', '.len()')]:
        obj = f'object HM {{\n    val m: shared {ty}\n}}\n'
        for rn, setup in [('copy', 'val d = m'), ('field', 'val h = HM(m)\nval d = h.m'), ('element', 'val l = [m]\nval d = l[0]')]:
            head = f'val m = shared {ty}()\n{setup}\n'
            wr = 'for k in range(2000) { %s' + put + ' }'
            rd = 'println("{%s' + size + '}")'
            sp = 'spawn("t") { %s return 0 }\n'
            bad[f'{name}.{rn}.task_reads'] = program(head + sp % (rd % 'd') + wr % 'm', obj)
            bad[f'{name}.{rn}.task_writes'] = program(head + sp % (wr % 'd') + rd % 'm', obj)
            good[f'{name}.{rn}.readers'] = program(head + sp % (rd % 'd') + rd % 'm', obj)
    # A task that is the result on some ways out only, and one that is over
    # or returned on all of them.
    run = 'val c = h.c\nval t = spawn("t") { return look(c) }\n'
    other = 'val z = spawn("z") { return 1 }\nreturn z.take()'
    def hands(body):
        return 'func go(h: Holder, n: Int) -> Task[Int] {\n' + indent(body) + '\n}\n'
    use = 'val h = Holder(cell)\nval t = go(h, 2)\nprintln("{await t}")\n' + WRITES
    bad['result.some_path'] = program(use, hands(run + 'if n == 1 { return t.take() }\n' + other))
    bad['result.of_a_turn'] = program(use, hands(
        'val c = h.c\nfor i in range(3) {\n    val t = spawn("t") { return look(c) }\n    if i == n { return t.take() }\n}\n' + other))
    bad['result.relayed'] = program(use.replace('go(h, 2)', 'on(h)'), hands(run + 'if n == 1 { return t.take() }\n' + other) +
                                    'func on(h: Holder) -> Task[Int] {\n    val t = go(h, 2)\n    return t.take()\n}\n')
    good['result.or_awaited'] = program(use, hands(run + 'if n == 1 { return t.take() }\nval v = await t\n' + other))
    good['result.relayed'] = program(use.replace('go(h, 2)', 'on(h)'), hands(run + 'return t.take()') +
                                     'func on(h: Holder) -> Task[Int] {\n    val t = go(h, 2)\n    return t.take()\n}\n')
    for name, how in [('taken', 'val t = go(h, 2)\nval u = t.take()\nprintln("{await u}")'),
                      ('var', 'var t = go(h, 2)\nprintln("{await t}")'),
                      ('inline', 'println("{await go(h, 2)}")'), ('bound', 'val r = await go(h, 2)')]:
        good[f'await.{name}'] = program('val h = Holder(cell)\n' + how + '\n' + WRITES, hands(run + 'return t.take()'))
    sp = 'val h = Holder(cell)\nval d = h.c\n{k} t = spawn("t") {{ return look(d) }}\n'
    good['await.spawn_taken'] = program(sp.format(k='val') + 'val u = t.take()\nprintln("{await u}")\n' + WRITES)
    good['await.spawn_var'] = program(sp.format(k='var') + 'println("{await t}")\n' + WRITES)
    bad['await.var_replaced'] = program(sp.format(k='var') + 't = one()\nprintln("{await t}")\n' + WRITES,
                                        'func one() -> Task[Int] {\n    val t = spawn("u") { return 1 }\n    return t.take()\n}\n')
    # A holder lent through a checked pointer.
    ptr = 'func go(h: *Holder) {\n    val d = h.c\n    spawn("t") { println("task {look(d)}") return 0 }\n}\n'
    bump = 'func bump(h: *Holder) {\n    val c = h.c\n    for k in range(20000) { c.v += 1 }\n}\n'
    bad['pointer.start'] = program('var h = Holder(cell)\ngo(h)\n' + WRITES, ptr)
    bad['pointer.access'] = program('var h = Holder(cell)\nval d = h.c\nspawn("t") { println("task {look(d)}") return 0 }\nbump(h)', bump)
    bad['pointer.service'] = program('var a = Svc(shared Cell(0))\na.start()\nrd(a)', svc + 'func rd(s: *Svc) { println("{s.c.v}") }\n')
    good['pointer.before'] = program('var h = Holder(cell)\nbump(h)\ngo(h)', ptr + bump)
    good['pointer.other'] = program('var h = Holder(cell)\ngo(h)\nvar k = Holder(shared Cell(1))\nlet_be(k)', ptr + 'func let_be(h: *Holder) { println("on") }\n')
    # A handle that comes out of a channel in the callee.
    take = 'func go(ch: shared Channel[shared Cell]) {\n    val d = ch.recv()\n    spawn("t") { println("task {look(d)}") return 0 }\n}\n'
    drain = 'func drain(ch: shared Channel[shared Cell]) {\n    spawn("t") { val c = ch.recv() c.v += 1 println("{c.v}") return 0 }\n}\n'
    put = 'func put(ch: shared Channel[shared Cell], c: shared Cell) { ch.send(c) }\n'
    mk = 'val ch = shared Channel[shared Cell](2)\n'
    bad['channel.helper'] = program(mk + 'put(ch, cell)\ngo(ch)\n' + WRITES, take + put)
    bad['channel.sent_out'] = program(mk + 'go(Holder(shared Cell(1)), ch)\nval d = ch.recv()\nd.v += 1',
                                      'func go(h: Holder, ch: shared Channel[shared Cell]) {\n    val d = h.c\n    spawn("t") { println("task {look(d)}") return 0 }\n    ch.send(d)\n}\n')
    good['channel.new_sent'] = program(mk + 'drain(ch)\nval c = shared Cell(1)\nc.v = 3\nch.send(c)', drain)
    good['channel.fed'] = program(mk + 'feed(ch, shared Cell(1))', drain + 'func feed(ch: shared Channel[shared Cell], c: shared Cell) {\n    drain(ch)\n    ch.send(c)\n}\n')
    # Services that share what holds no object of theirs.
    for name, ty, end in [('channel', 'Channel[Int]', 'self.done.send(1)'), ('lock', 'Mutex[Int]', 'self.done.lock().set(1)')]:
        two = ('object Job {\n    val c: shared Cell\n    val done: shared ' + ty + '\n    init(done: shared ' + ty + ') {\n        self.c = shared Cell(0)\n'
               '        self.done = done\n    }\n    func start() {\n        val c = self.c\n        val done = self.done\n        spawn("t") { c.v += 1 ' +
               end.replace('self.', '') + ' return 0 }\n    }\n}\n')
        made = 'val done = shared Channel[Int](2)\n' if name == 'channel' else 'val done = shared Mutex(0)\n'
        good[f'service.shared_{name}'] = program(made + 'var a = Job(done)\na.start()\nvar b = Job(done)\nb.start()', two)
        bad[f'service.shared_{name}_twice'] = program(made + 'var a = Job(done)\na.start()\na.start()', two)
    # The same service behind an interface: the call goes to a signature,
    # which states what every type that implements it does (#2555).
    face = 'interface Runs {\n    func start()\n    func hand() -> shared Cell\n    func take(c: shared Cell)\n}\n'
    impl = ('object %s impl Runs {\n    var c: shared Cell\n    init(c: shared Cell) { self.c = c }\n'
            '    func start() {\n        %s\n        spawn("t") { for k in range(2000) { c.v += 1 } return 0 }\n    }\n'
            '    func hand() -> shared Cell { return self.c }\n    func take(c: shared Cell) { self.c = c }\n}\n')
    isvc = face + impl % ('Svc', 'val c = self.c')
    a, b = 'var a: Runs = Svc(shared Cell(0))\n', 'var b: Runs = Svc(shared Cell(0))\n'
    good['interface.two'] = program(a + b + 'a.start()\nb.start()', isvc)
    good['interface.per_turn'] = program('for i in range(3) {\n    var a: Runs = Svc(shared Cell(i))\n    a.start()\n}', isvc)
    good['interface.given_new'] = program(a + b + 'a.take(shared Cell(1))\na.start()\nb.start()', isvc)
    good['interface.beside_cell'] = program(a + 'a.start()\n' + WRITES, isvc)
    bad['interface.on_cell'] = program('var a: Runs = Svc(cell)\na.start()\n' + WRITES, isvc)
    bad['interface.twice'] = program(a + 'a.start()\na.start()', isvc)
    bad['interface.each_turn'] = program(a + 'for i in range(3) { a.start() }', isvc)
    bad['interface.one_cell'] = program('var a: Runs = Svc(cell)\nvar b: Runs = Svc(cell)\na.start()\nb.start()', isvc)
    bad['interface.per_turn_of_outer'] = program('for i in range(3) {\n    var a: Runs = Svc(cell)\n    a.start()\n}', isvc)
    bad['interface.copied'] = program(a + 'var b = a.copy()\na.start()\nb.start()', isvc)
    bad['interface.replaced'] = program(a + b + 'a = Svc(cell)\nb = Svc(cell)\na.start()\nb.start()', isvc)
    bad['interface.of_other'] = program(a + 'var b: Runs = Svc(a.hand())\na.start()\nb.start()', isvc)
    bad['interface.handed'] = program(a + 'val d = a.hand()\na.start()\nd.v += 1', isvc)
    bad['interface.given_one'] = program(a + b + 'a.take(cell)\nb.take(cell)\na.start()\nb.start()', isvc)
    # One of the types that implement it takes its object from elsewhere.
    queue = ('val Q: Channel[shared Cell] = Channel[shared Cell](2)\n' + isvc +
             impl % ('Queued', 'self.c = Q.recv()\n        val c = self.c'))
    bad['interface.other_type'] = program(
        'Q.send(same(cell))\nQ.send(same(cell))\n' + (a + b).replace('Svc(', 'Queued(') + 'a.start()\nb.start()', queue)
    # The callee is reached, or gets the handle, in other ways (#2555).
    c = 'spawn("t") { println("task {look(c)}") return 0 }'
    ways = {
        'interface_lent': (isvc + 'func run(var s: Runs) { s.start() }\n', 'var s = Svc(cell)\nrun(s)'),
        'interface_generic': (isvc + 'func run[T: Runs](var s: T) { s.start() }\n', 'var s = Svc(cell)\nrun(s)'),
        'interface_element': (isvc, 'var l: [Runs] = []\nl.push(Svc(cell))\nl[0].start()'),
        'interface_default': ('interface Gives {\n    func hand() -> shared Cell\n    func start() {\n        val c = self.hand()\n        ' + c +
                              '\n    }\n}\nobject Giver impl Gives {\n    val c: shared Cell\n    func hand() -> shared Cell { return self.c }\n}\n',
                              'var s = Giver(cell)\ns.start()'),
        'init': ('object Sys {\n    val c: shared Cell\n    init(h: Holder) {\n        self.c = h.c\n        val c = h.c\n        ' +
                 c.replace(' return 0', '') + '\n    }\n}\n', 'val s = Sys(Holder(cell))'),
        'generic_object': ('object Of[T] {\n    val c: shared Cell\n    val t: T\n    init(c: shared Cell, t: T) {\n        self.c = c\n        self.t = t\n    }\n'
                           '    func go() {\n        val c = self.c\n        ' + c + '\n    }\n}\n', 'var s = Of[Int](cell, 1)\ns.go()'),
        'map_field': ('object InMap {\n    var m: Map[Int, shared Cell]\n    init(c: shared Cell) {\n        self.m = Map[Int, shared Cell]()\n        self.m.put(1, c)\n    }\n'
                      '    func go() {\n        val c = self.m.get(1)\n        if c == null { return }\n        ' + c + '\n    }\n}\n',
                      'var s = InMap(cell)\ns.go()'),
        'weak_field': ('object Weak { val w: weak Cell }\nfunc go(h: Weak) {\n    val c = h.w.shared()\n    if c == null { return }\n    ' + c + '\n}\n',
                       'go(Weak(cell.weak()))'),
        'defer': (start + 'func outer(h: Holder) {\n    defer go(h)\n    println("x")\n}\n', 'outer(Holder(cell))'),
        'in_a_task': (start + 'func outer(h: Holder) {\n    val g = h.c\n    val t = spawn("u") { go(Holder(g)) return 0 }\n    val r = await t\n}\n',
                      'outer(Holder(cell))'),
        'function_element': (start, 'val fs = [go]\nfs[0](Holder(cell))'),
        'function_result': (start + 'func pick() -> func(Holder) -> Void { return go }\n', 'pick()(Holder(cell))'),
    }
    for name, (decls, call) in ways.items():
        bad[f'way.{name}'] = program(call + '\n' + WRITES, decls)
        # (A function value counts as started where it is made.)
        if not name.startswith('function_'):
            good[f'way.{name}.before'] = program(WRITES + '\n' + call, decls)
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
    bad_too, good_too = pairs()
    cells = ([('reject', n, p) for n, p in {**rejected(), **bad_too}.items()] +
             [('accept', n, p) for n, p in {**accepted(), **good_too}.items()])
    cells = [c for c in cells if a.k in f'{c[0]}.{c[1]}']
    tmp = a.keep or tempfile.mkdtemp(prefix='handle_route_')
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
        ok = (rc == 0) if want == 'accept' else (rc != 0 and codes == ['E0379'])
        n = sum(l.startswith('error[') for l in text.split('\n'))
        return ok, want, name, mode or 'marked', codes, n, text
    bad = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = list(ex.map(one, jobs))
    for ok, want, name, mode, codes, n, text in res:
        if a.list:
            print('ok  ' if ok else 'FAIL', want, name, mode, ','.join(codes) or 'accepted', n)
        elif not ok:
            print(f'FAIL {want} {name} [{mode}]: {",".join(codes) or "accepted"}')
        bad += not ok
    print(f'handle_route_matrix{"" if bad else " OK"}: {len(res) - bad} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        import shutil
        shutil.rmtree(tmp)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
