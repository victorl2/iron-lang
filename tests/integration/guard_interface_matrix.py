#!/usr/bin/env python3
"""A handle to an interface value taken from a lock's guard (#3871).

A handle that a guard gives out ends before the guard, and nothing that it
reaches leaves the lock (manual 6.9.8). For an object the type shows what is
reached; for an interface value its implementors do. Every program is written
twice, with the interface and with its one implementor in the lock, and both
must have the same answer:

  reject   the handle, or an object it reaches, is used with no lock held
           (E0379, and E0380 for the uses of a global beside it). ThreadSanitizer reports each of them (--tsan);
  accept   it is used under the guard only;
  over     refused for both, and no race as written: what left the lock is used
           while the guard is still held, or by nobody; `swap`; and a `readonly`
           method under a read guard, which may write behind a handle.

The programs of `alone` have no such twin: other implementors, and an
interface with none.

    guard_interface_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [--tsan] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

BODY = '''    func up() { self.c.v += 1 }
    func add(n: Int) { self.c.v += n }
    func link(c: shared Cell) { self.c = c }
    func swap(c: shared Cell) -> shared Cell {
        val old = self.c
        self.c = c
        return old
    }
    readonly func see() -> Int { return self.c.v }
    readonly func cell() -> shared Cell { return self.c }
    readonly func spill() { kept.lock().set(self.c) }
}
'''
HEAD = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
val kept = Mutex(shared Cell(0))
interface Sh {
    func up()
    func add(n: Int)
    func link(c: shared Cell)
    func swap(c: shared Cell) -> shared Cell
    readonly func see() -> Int
    readonly func cell() -> shared Cell
    readonly func spill()
}
object Cs impl Sh {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
''' + BODY + '''func bump(c: shared Cell) {
    val own = Mutex(0)
    for i in range(20000) {
        own.lock().set(i)
        c.v += 1
    }
}
'''
MADE = {
    'Sh': '''func made() -> shared Sh {
    val x: Sh = Cs(shared Cell(0))
    return shared x.take()
}
''',
    'Cs': 'func made() -> shared Cs { return shared Cs(shared Cell(0)) }\n',
}
HELP = '''func up_of(s: shared %T) { s.up() }
func see_of(s: shared %T) -> Int { return s.see() }
func cell_of(s: shared %T) -> shared Cell { return s.cell() }
func same(s: shared %T) -> shared %T { return s }
func ups(s: shared %T) { for i in range(20000) { s.up() } }
func run(f: func() -> Void) { f() }
object Bag {
    var s: shared %T
    init(s: shared %T) { self.s = s }
}
object One { val s: shared %T }
'''

# What the lock holds, how it is made, and the handle under `$`, which is what
# `get()` gave.
SHAPES = {
    'handle': ('Mutex[shared %T]', 'made()', '$'),
    'list': ('Mutex[[shared %T]]', '[made()]', '$[0]'),
    'field': ('Mutex[One]', 'One(made())', '$.s'),
    'behind': ('Mutex[shared Bag]', 'shared Bag(made())', '$.s'),
    'rwlock': ('RWLock[shared %T]', 'made()', '$'),
}

BIND = 'val g = m.%L()\nval x = g.get()\n'
# `@`: the handle under a temporary guard; `~`: under `x`, taken from the
# guard `g` that is held to the end of the function.
GOOD = {
    'up': '@.up()',
    'add': '@.add(2)',
    'see': 'if @.see() < 0 { return }',
    'link_new': '@.link(shared Cell(1))',
    'two_steps': '@.up()\n@.up()',
    'bound_up': BIND + 'for i in range(100) { ~.up() }',
    'bound_see': BIND + 'if ~.see() < 0 { return }',
    'bound_link_new': BIND + '~.link(shared Cell(1))\n~.up()',
}
BAD = {
    'cell': 'val c = @.cell()\nbump(c)',
    'cell_after': 'var c = shared Cell(0)\nif true {\n    val g = m.%L()\n    val x = g.get()\n    c = ~.cell()\n}\nbump(c)',
    'link_named': '@.link(gone)\nbump(gone)',
    'link_after': 'if true {\n    val g = m.%L()\n    val x = g.get()\n    ~.link(gone)\n}\nbump(gone)',
}
OVER = {
    # (The object comes out and another goes in: only one task ever has it.)
    'swap': 'val c = @.swap(shared Cell(1))\nbump(c)',
    'cell_given': 'bump(@.cell())',
    'cell_bound': BIND + 'val c = ~.cell()\nbump(c)',
    'link_bound': BIND + '~.link(gone)\nbump(gone)',
    'spill': '@.spill()\nbump(kept.lock().get())',
}
# Of a list the lock holds.
EACH = {
    'len': 'if m.lock().get().len() < 0 { return }',
    'indexed': BIND + 'for i in range(x.len()) { x[i].up() }',
    'each': BIND + 'for s in x { s.up() }',
    'each_given': BIND + 'for s in x {\n    up_of(s)\n    if see_of(s) < 0 { return }\n}',
}
EACH_OVER = {'each_cell': BIND + 'for s in x { bump(s.cell()) }'}
EACH_BAD = {
    'each_cell_after': 'var c = shared Cell(0)\nif true {\n    val g = m.lock()\n    val x = g.get()\n    for s in x { c = s.cell() }\n}\nbump(c)',
    'each_kept': 'var l = [made()]\nif true {\n    val g = m.lock()\n    val x = g.get()\n    for s in x { l.push(s) }\n}\nups(l[1])',
    'each_captured': 'var fs = [func() {}]\nif true {\n    val g = m.lock()\n    val x = g.get()\n    for s in x { fs.push(func() { ups(s) }) }\n}\nfs[1]()',
    'each_unheld': 'val x = m.lock().get()\nfor s in x { ups(s) }',
    'each_temporary': 'for s in m.lock().get() { ups(s) }',
}
# Of the handle itself, not of one inside a place.
GOOD_WHOLE = {
    'given_up': 'up_of(@)',
    'given_see': 'if see_of(@) < 0 { return }',
    'bound_given': BIND + 'up_of(~)\nif see_of(~) < 0 { return }',
}
BAD_WHOLE = {
    'kept': 'val s = @\nups(s)',
    'given_cell': 'val c = cell_of(@)\nbump(c)',
    'given_same': 'val s = same(@)\nups(s)',
    'copied': 'var s = made()\nif true {\n    val g = m.%L()\n    s = g.get()\n}\nups(s)',
    'stored': 'var b = Bag(made())\nif true {\n    val g = m.%L()\n    val x = g.get()\n    b.s = x\n}\nups(b.s)',
    'captured': 'var fs = [func() {}]\nif true {\n    val g = m.%L()\n    val x = g.get()\n    fs.push(func() { ups(x) })\n}\nfs[1]()',
    'listed': 'val l = [@]\nups(l[0])',
}


def lines(text, by=1):
    return ''.join('    ' * by + l + '\n' for l in text.split('\n'))


def program(decls, lock, make, use):
    return ('import atomic\n' if 'AtomicInt' in decls else '') + decls + (f'val gone = shared Cell(0)\nfunc use(m: shared {lock}) {{\n{lines(use)}}}\n'
                    f'func main() {{\n    val m = shared {lock.split("[")[0]}({make})\n'
                    '    val ready = Channel[Int](1)\n    val t = spawn("t") {\n        ready.send(1)\n        for i in range(5) { use(m) }\n        return 1\n    }\n'
                    '    if ready.recv() == null { return }\n    for i in range(5) { use(m) }\n    println("{await t}")\n}\n')


def twins():
    for shape, (lock, make, at) in SHAPES.items():
        take = 'write' if lock.startswith('RWLock') else 'lock'
        whole = at == '$'
        for want, table, asked in (('accept', GOOD, True), ('reject', BAD, True), ('over', OVER, True),
                                   ('accept', EACH, shape == 'list'), ('reject', EACH_BAD, shape == 'list'), ('over', EACH_OVER, shape == 'list'), ('accept', GOOD_WHOLE, whole), ('reject', BAD_WHOLE, whole)):
            for name, use in table.items() if asked else ():
                use = use.replace('@', at.replace('$', f'm.{take}().get()')).replace('~', at.replace('$', 'x')).replace('%L', take)
                for t in ('Sh', 'Cs'):
                    yield want, f'{shape}.{name}.{t}', program(
                        HEAD + MADE[t] + HELP.replace('%T', t), lock.replace('%T', t), make, use)
    # A read guard: what is written through it is not ordered with the others.
    for want, name, use in (('over', 'see', 'if m.read().get().see() < 0 { return }'),
                            ('reject', 'up', 'for i in range(20000) { m.read().get().up() }'),
                            ('accept', 'each_plain', 'val g = m.read()\nval x = g.get()\nfor s in x { if s.c.v < 0 { return } }'),
                            ('reject', 'each_place', 'val g = m.read()\nval x = g.get()\nfor i in range(20000) { for s in x { s.c.v += 1 } }'),
                            ('reject', 'each_up', 'val g = m.read()\nval x = g.get()\nfor s in x { ups(s) }'),
                            ('reject', 'cell', 'bump(m.read().get().cell())')):
        # (An interface shows no fields.)
        for t in ('Cs',) if '.c.v' in use else ('Sh', 'Cs'):
            yield want, f'read.{name}.{t}', program(HEAD + MADE[t] + HELP.replace('%T', t), *((f'RWLock[[shared {t}]]', '[made()]') if name.startswith('each') else (f'RWLock[shared {t}]', 'made()')), use)


def alone():
    base = HEAD + MADE['Sh'] + HELP.replace('%T', 'Sh')
    plain = 'object Num impl Sh {\n    var n: Int\n    init(n: Int) { self.n = n }\n' + re.sub(
        r'self\.c\.v', 'self.n', BODY).replace('{ self.c = c }', '{ self.n = c.v }').replace(
        'val old = self.c\n        self.c = c\n        return old', 'return c').replace(
        'return self.c }', 'return blank }').replace('kept.lock().set(self.c)', 'kept.lock().set(blank)')
    num = 'val blank = shared Cell(0)\n' + plain + 'func num() -> shared Sh {\n    val x: Sh = Num(1)\n    return shared x.take()\n}\n'
    lock = 'Mutex[shared Sh]'
    # One implementor of two hands its object out: which one is in the lock is not known.
    yield 'accept', 'two.up', program(base + num, lock, 'num()', 'm.lock().get().up()')
    yield 'reject', 'two.cell', program(base + num, lock, 'made()', 'val c = m.lock().get().cell()\nbump(c)')
    # A method that every implementor inherits.
    said = HEAD.replace('    readonly func spill()\n', '    readonly func spill()\n    func twice() {\n        self.up()\n        self.up()\n    }\n    readonly func mine() -> shared Cell { return self.cell() }\n')
    said += MADE['Sh'] + HELP.replace('%T', 'Sh')
    yield 'accept', 'default.twice', program(said, lock, 'made()', 'm.lock().get().twice()')
    yield 'reject', 'default.mine', program(said, lock, 'made()', 'val c = m.lock().get().mine()\nbump(c)')
    # Globals that hold no handle say nothing of what leaves; one that does may be the way out.
    logged = '''val names = ["a", "b"]
var level = 1
val loose = shared Cell(0)
interface Log {
    func plain()
    func other()
}
object Lg impl Log {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
    func plain() {
        println(names[0])
        self.c.v += level
    }
    func other() { self.c = loose }
}
func lg() -> shared Log {
    val x: Log = Lg()
    return shared x.take()
}
'''
    yield 'accept', 'global.plain', program(HEAD + logged, 'Mutex[shared Log]', 'lg()', 'm.lock().get().plain()')
    yield 'reject', 'global.handle', program(HEAD + logged, 'Mutex[shared Log]', 'lg()', 'm.lock().get().other()\nbump(loose)')
    # What a global lock or channel holds decides, and so does a handle to an
    # object that never changes. `Lx` is asked with each as `out`.
    for want, name, decl, use in (
            ('accept', 'mutex', 'val gl = Mutex(0)', 'gl.lock().set(self.c.v)'),
            ('accept', 'rwlock', 'val gl = RWLock([1])', 'if gl.read().get().len() < 0 { return }'),
            ('accept', 'atomic', 'val gl = AtomicInt.new(0)', 'gl.add(1)'),
            ('accept', 'channel', 'val gl = Channel[Int](100000)', 'gl.send(1)'),
            ('accept', 'frozen', 'object Fix { val n: Int }\nval gl = shared Fix(1)', 'self.c.v += gl.n'),
            ('over', 'mutex_of_cell', 'val gl = Mutex(shared Cell(0))', 'gl.lock().set(self.c)'),
            ('over', 'mutex_of_list', 'val gl = Mutex([shared Cell(0)])', 'gl.lock().set([self.c])'),
            ('over', 'mutex_of_optional', 'val gl = Mutex[shared Cell?](null)', 'gl.lock().set(self.c)'),
            ('over', 'mutex_of_interface', 'val gl = Mutex[[shared Out]]([])', 'gl.lock().set([])'),
            ('over', 'channel_of_cell', 'val gl = Channel[shared Cell](100000)', 'gl.send(self.c)'),
            ('over', 'lock_in_object', 'object App { val m: Mutex[shared Cell] }\nval gl = shared App(Mutex(shared Cell(0)))', 'gl.m.lock().set(self.c)'),
            ('over', 'lock_in_lock', 'val gl = Mutex(shared Mutex(shared Cell(0)))', 'gl.lock().get().lock().set(self.c)')):
        t = f'''{decl}
interface Out {{ func out() }}
object Lx impl Out {{
    var c: shared Cell
    init() {{ self.c = shared Cell(0) }}
    func out() {{ {use} }}
}}
func lx() -> shared Out {{
    val x: Out = Lx()
    return shared x.take()
}}
'''
        yield want, 'guarded.' + name, program(HEAD + t, 'Mutex[shared Out]', 'lx()', 'm.lock().get().out()')
    given = '''object Fix { val n: Int }
interface Out {
    func put(ch: shared Channel[Int], f: shared Fix)
    func keep(l: shared Mutex[shared Cell])
    readonly func last() -> shared Fix
}
object Lx impl Out {
    var c: shared Cell
    var f: shared Fix
    init() {
        self.c = shared Cell(0)
        self.f = shared Fix(1)
    }
    func put(ch: shared Channel[Int], f: shared Fix) {
        self.f = f
        ch.send(f.n)
    }
    func keep(l: shared Mutex[shared Cell]) { l.lock().set(self.c) }
    readonly func last() -> shared Fix { return self.f }
}
func lx() -> shared Out {
    val x: Out = Lx()
    return shared x.take()
}
val one = shared Fix(2)
val out = shared Channel[Int](100000)
val safe = shared Mutex(shared Cell(0))
'''
    for want, name, use in (('accept', 'given.frozen', 'm.lock().get().put(out, one)'),
                            ('accept', 'gives.frozen', 'val f = m.lock().get().last()\nif f.n < 0 { return }'),
                            ('over', 'given.lock', 'm.lock().get().keep(safe)')):
        yield want, name, program(HEAD + given, 'Mutex[shared Out]', 'lx()', use)
    # A global object that changes: read, or a way for an object to go in or out.
    for want, name, use in (
            ('accept', 'read', 'self.c.v += conf.n + conf.names.len()'),
            ('accept', 'read_deep', 'self.c.v += conf.spare.v'),
            ('over', 'taken', 'self.c = conf.spare'),
            ('over', 'taken_by_local', 'val x = conf\n        self.c = x.spare'),
            ('over', 'taken_by_function', 'self.c = spare_of(conf)'),
            ('over', 'taken_by_nothing_named', 'self.c = spare()'),
            ('over', 'taken_from_list', 'self.c = conf.all[0]'),
            ('over', 'function_value', 'self.c = pick()'),
            ('over', 'stored', 'conf.spare = self.c'),
            ('over', 'stored_by_local', 'val x = conf\n        x.spare = self.c'),
            ('over', 'stored_by_function', 'stash(conf, self.c)'),
            ('over', 'stored_in_list', 'conf.all.push(self.c)'),
            ('over', 'sent', 'conf.out.send(self.c)')):
        t = f'''object Conf {{
    val names: [String]
    val n: Int
    var spare: shared Cell
    var all: [shared Cell]
    val out: shared Channel[shared Cell]
    init() {{
        self.names = ["a"]
        self.n = 1
        self.spare = shared Cell(0)
        self.all = [shared Cell(0)]
        self.out = shared Channel[shared Cell](100000)
    }}
}}
val conf = shared Conf()
val pick: func() -> shared Cell = spare
func spare() -> shared Cell {{ return conf.spare }}
func spare_of(f: shared Conf) -> shared Cell {{ return f.spare }}
func stash(f: shared Conf, c: shared Cell) {{ f.spare = c }}
interface Out {{ func out() }}
object Lx impl Out {{
    var c: shared Cell
    init() {{ self.c = shared Cell(0) }}
    func out() {{
        {use}
    }}
}}
func lx() -> shared Out {{
    val x: Out = Lx()
    return shared x.take()
}}
'''
        yield want, 'conf.' + name, program(HEAD + t, 'Mutex[shared Out]', 'lx()', 'm.lock().get().out()')
    # A channel in a field is a way out as a global one is.
    pipe = '''interface Out { func snd() }
object Lx impl Out {
    val q: shared Channel[shared Cell]
    var c: shared Cell
    init(q: shared Channel[shared Cell]) {
        self.q = q
        self.c = shared Cell(0)
    }
    func snd() { self.q.send(self.c) }
}
func lx() -> shared Out {
    val x: Out = Lx(pipe)
    return shared x.take()
}
val pipe = shared Channel[shared Cell](100000)
'''
    yield 'reject', 'pipe.interface', program(HEAD + pipe, 'Mutex[shared Out]', 'lx()', 'm.lock().get().snd()\nbump(pipe.recv())')
    yield 'reject', 'pipe.object', program(HEAD + pipe, 'Mutex[shared Lx]', 'shared Lx(pipe)', 'm.lock().get().snd()\nbump(pipe.recv())')
    # A `threadsafe func` that captured a lock of its own around the object.
    hook = '''interface Out {
    func up()
    func hook() -> threadsafe func() -> Void
    func hand()
}
object Lx impl Out {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
    func up() { self.c.v += 1 }
    func hook() -> threadsafe func() -> Void {
        val l = shared Mutex(self.c)
        val f: threadsafe func() -> Void = func() {
            val g = l.lock()
            val x = g.get()
            x.v += 1
        }
        return f
    }
    func hand() { line.send(self.hook()) }
}
func lx() -> shared Out {
    val x: Out = Lx()
    return shared x.take()
}
val line = Channel[threadsafe func() -> Void](100000)
'''
    turns = 'for i in range(20000) {\n    f()\n    m.lock().get().up()\n}'
    for t, make in (('Out', 'lx()'), ('Lx', 'shared Lx()')):
        yield 'reject', f'hook.returned.{t}', program(HEAD + hook, f'Mutex[shared {t}]', make, 'val f = m.lock().get().hook()\n' + turns)
        yield 'reject', f'hook.sent.{t}', program(HEAD + hook, f'Mutex[shared {t}]', make, 'm.lock().get().hand()\nval f = line.recv()\n' + turns)
    # A `readonly` method on a part of what a read guard hands out may write behind
    # a handle in it.
    part = '''interface Tick {
    readonly func tick()
    readonly func look() -> Int
}
object Sub impl Tick {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
    readonly func tick() { hit(self.c) }
    readonly func look() -> Int { return self.c.v }
}
func hit(c: shared Cell) { c.v += 1 }
func sub() -> shared Tick {
    val x: Tick = Sub()
    return shared x.take()
}
object Nd {
    val b: shared Sub
    val t: shared Tick
}
'''
    one, many = ('RWLock[shared Nd]', 'shared Nd(shared Sub(), sub())'), ('RWLock[[shared Nd]]', '[shared Nd(shared Sub(), sub())]')
    read = 'val g = m.read()\nval x = g.get()\n'
    for name, lock, use in (('field', one, 'x.b.%s()'), ('interface', one, 'x.t.%s()'), ('index', many, 'x[0].t.%s()'),
                            ('loop', many, 'for s in x { s.b.%s() }'), ('loop_interface', many, 'for s in x { s.t.%s() }'),
                            ('temporary', one, 'm.read().get().t.%s()')):
        yield 'reject', 'part.tick_' + name, program(HEAD + part, *lock, read + 'for i in range(20000) { ' + use % 'tick' + ' }').replace('val gone = shared Cell(0)\n', '')
        # (With no global that holds a handle, few programs need these facts.)
        look = use.replace('%s()', 'look()').replace('{ s', '{ if s').replace('look() }', 'look() < 0 { return } }')
        yield 'accept', 'part.look_' + name, program(HEAD + part, *lock, read + (look if 'for ' in look else f'if {look} < 0 {{ return }}'))
    # By value, in an object and in a handle to one.
    held = 'object Crate {\n    var s: Sh\n    init() { self.s = Cs(shared Cell(0)) }\n}\n'
    by = 'Mutex[shared Crate]'
    yield 'accept', 'value.up', program(base + held, by, 'shared Crate()', 'm.lock().get().s.up()')
    yield 'reject', 'value.cell', program(base + held, by, 'shared Crate()', 'val c = m.lock().get().s.cell()\nbump(c)')
    yield 'reject', 'value.kept', program(base + held, by, 'shared Crate()', 'val b = m.lock().get()\nfor i in range(20000) { b.s.up() }')
    yield 'reject', 'value.link', program(base + held, by, 'shared Crate()', 'm.lock().get().s.link(gone)\nbump(gone)')
    # No implementor has a handle in it: the interface value itself is still shared.
    tally = '''interface Tally {
    func hit()
    readonly func total() -> Int
}
object Tal impl Tally {
    var n: Int
    init(n: Int) { self.n = n }
    func hit() { self.n += 1 }
    readonly func total() -> Int { return self.n }
}
func tal() -> shared Tally {
    val x: Tally = Tal(0)
    return shared x.take()
}
'''
    yield 'accept', 'plain.hit', program(HEAD + tally, 'Mutex[shared Tally]', 'tal()', 'm.lock().get().hit()\nif m.lock().get().total() < 0 { return }')
    yield 'accept', 'plain.bound', program(HEAD + tally, 'Mutex[shared Tally]', 'tal()', 'val g = m.lock()\nval x = g.get()\nfor i in range(100) { x.hit() }')
    yield 'reject', 'plain.kept', program(HEAD + tally, 'Mutex[shared Tally]', 'tal()', 'val x = m.lock().get()\nfor i in range(20000) { x.hit() }')
    # A program with no `main`: another implementor may be anywhere.
    unseen = HEAD[:HEAD.index('object Cs')]
    for want, name, use in (('accept', 'up', 'm.lock().get().up()'), ('accept', 'link_new', 'm.lock().get().link(shared Cell(1))'),
                            ('reject', 'cell', 'val c = m.lock().get().cell()\nc.v = 1'), ('reject', 'link', 'm.lock().get().link(gone)')):
        yield want, 'unseen.' + name, unseen + 'val gone = shared Cell(0)\nfunc use(m: shared Mutex[shared Sh]) {\n' + lines(use) + '}\n'


def run(cmd, env=None, cwd=None):
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, cwd=cwd, env=dict(os.environ, **(env or {})))
    return r.returncode, r.stdout + r.stderr


def verdict(ironc, want, path, mode):
    rc, text = run([ironc, 'check', path, f'--borrow-check={mode}'])
    codes = sorted(set(re.findall(r'^error\[(E\d+)\]', text, re.M)))
    return (rc == 0) if want == 'accept' else (rc != 0 and 'E0379' in codes and set(codes) <= {'E0379', 'E0380'}), ','.join(codes) or f'exit {rc}'


def sanitized(ironc, want, path):
    """Built without the checker: three runs with no race, or up to twelve
    until one is reported, which a single run may miss."""
    exe = path[:-5] + '.bin'
    rc, text = run([ironc, 'build', path, '--borrow-check=off', '-o', exe], {'IRON_CFLAGS': '-fsanitize=thread -g -O1'}, os.path.dirname(path))
    if rc != 0:
        return False, 'not built: ' + text[:200]
    runs, seen = 0, False
    while runs < (12 if want == 'reject' else 3) and not seen:
        seen = 'data race' in run([exe])[1]
        runs += 1
    os.remove(exe)
    return seen == (want == 'reject'), f'{"a race" if seen else "no race"} in {runs} runs'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory(prefix='guard_interface_') as tmp:
        work, jobs = os.path.abspath(a.keep or tmp), []
        os.makedirs(work, exist_ok=True)
        for want, name, text in [*twins(), *alone()]:
            if a.k not in f'{want}.{name}' or (a.tsan and (want == 'over' or 'func main' not in text)):
                continue
            path = os.path.join(work, f'{want}.{name}.iron')
            with open(path, 'w') as f:
                f.write(text)
            jobs += [(want, name, path, m) for m in (['tsan'] if a.tsan else ['on', 'strict'])]

        def one(j):
            return sanitized(ironc, j[0], j[2]) if j[3] == 'tsan' else verdict(ironc, j[0], j[2], j[3])
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            answers = list(pool.map(one, jobs))
    wrong = 0
    for (want, name, _, mode), (ok, what) in zip(jobs, answers):
        wrong += not ok
        if a.list or not ok:
            print(f'{"ok  " if ok else "FAIL"} {want} {name} [{mode}]: {what}')
    print(f'guard_interface_matrix{"" if wrong else " OK"}: {len(jobs) - wrong} of {len(jobs)} answers as expected')
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
