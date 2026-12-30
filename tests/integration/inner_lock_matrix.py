#!/usr/bin/env python3
"""An object under a lock that is also named outside it (#3700).

What a lock holds may be named outside the lock too, and the lock orders only
its own users (manual 6.9.8). The thread rule has to see the access under the
lock however the lock is reached: it is behind a `shared` handle to an object
that threads may share as it is (`shared Bx`), or the function is given a
guard. Each way of reaching it is written

  reject   beside a task that uses the object by a name outside the lock, or
           under another lock. ThreadSanitizer reports each of them (--tsan);
  accept   with the same lock on both sides, however many names it has, with
           many locks and no object in two of them, or with nothing to race
           on;
  over     correct, and refused by what the rule says: the lock is not named
           the same way on both sides, and an object may be in two;
  gap      a race that is still accepted, with the issue that holds it.

The turns of a parallel `for` are compared by every build. A pair of turns that
both use the object under a lock is left to the checked modes, as elsewhere in
the manual; one that uses it outside is refused by every build (`every`).

    inner_lock_matrix.py IRONC [--jobs N] [--keep DIR] [--list] [--tsan] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

# (The lock of `rd` is its own. It keeps the read in the loop when the C is
# optimized, or the task is over before the other thread begins.)
CELL = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
func rd(c: shared Cell) -> Int {
    var a = 0
    val own = Mutex(0)
    for i in range(20000) {
        own.lock().set(i)
        a += c.v
    }
    println("r {a >= 0}")
    return a
}
object D {
    val c: shared Cell
    val n: Int
}
'''
BX = '''object Bx {
    val m: Mutex[D]
    init(v: D) { self.m = Mutex(v) }
    readonly func put() { for i in range(10000) { self.m.lock().get().c.v += 1 } }
    readonly func get() -> Int {
        val g = self.m.lock()
        return g.get().c.v
    }
}
'''
B = CELL + BX
BOTH = '''    readonly func both() {
        val t = spawn("t") { self.put() return 1 }
        for i in range(3000) { self.m.lock().get().c.v += 1 }
        self.put()
        await t
    }
'''
DROPS = '    drop { for i in range(3000) { self.c.v += 1 } }\n'
PUT = 'func put(g: MutexGuard[D]) { for i in range(3000) { g.get().c.v += 1 } }\n'
APP = 'object App { val b: shared Bx }\n'
KEEP = 'object App {\n    val b: shared Bx\n    init(b: shared Bx) { self.b = b }\n}\n'
PAIR = 'object App {\n    val b: shared Bx\n    val e: shared Bx\n}\n'
PICK = 'func pick(a: shared Bx, b: shared Bx) -> shared Bx { return b }\n'
CHANNEL = 'val ch = Channel[shared Bx](1)\n'
TAKE = 'val x = ch.recv()\n        x.put()'
SERVICE = '''object Srv {
    val b: shared Bx
    readonly func start() -> Task[Int] {
        val t = spawn("t") { self.b.put() return 1 }
        return t.take()
    }
    readonly func leave() { spawn("t") { self.b.put() } }
    readonly func stat() -> Int {
        self.b.put()
        return 1
    }
}
'''
FIN = '''object Fin {
    val m: shared Mutex[D]
    drop { for i in range(3000) { self.m.lock().get().c.v += 1 } }
}
'''
HOOK = 'object Hook { val f: threadsafe func() -> Void }\n'

# The same behind an interface: `sv(c)` is a `shared Sv` around `c`. A task
# cannot capture that one (E0379), it uses a `val` of the type `Sv`.
SV = '''threadsafe interface Sv {
    readonly func put()
    readonly func get() -> Int
    readonly func twice() {
        self.put()
        self.put()
    }
}
func sv(c: shared Cell) -> shared Sv {
    val x: Sv = Bx(D(c, 1))
    return shared x.take()
}
'''
BX_SV = BX.replace('object Bx {', 'object Bx impl Sv {')
NOP = 'object Nop impl Sv {\n    val n: Int\n    readonly func put() {}\n    readonly func get() -> Int { return self.n }\n}\n'
FAR = 'object Far impl Sv {\n    val next: shared Bx\n    readonly func put() { self.next.put() }\n    readonly func get() -> Int { return self.next.get() }\n}\n'
LOG = 'threadsafe interface Out { readonly func put() }\nobject Log impl Out {\n    val next: Sv\n    readonly func put() { self.next.put() }\n}\n'
# One that can be copied: each copy has a handle to the one lock.
BS = '''object Bs impl Sv {
    val m: shared Mutex[D]
    readonly func put() { for i in range(3000) { self.m.lock().get().c.v += 1 } }
    readonly func get() -> Int { return self.m.lock().get().c.v }
}
'''
TW = '''threadsafe interface Tw {
    readonly func one()
    readonly func other()
}
object Bz impl Tw {
    val m: Mutex[D]
    val k: Mutex[D]
    init(v: D, w: D) {
        self.m = Mutex(v)
        self.k = Mutex(w)
    }
    readonly func one() { for i in range(3000) { self.m.lock().get().c.v += 1 } }
    readonly func other() { for i in range(3000) { self.k.lock().get().c.v += 1 } }
}
'''
BV = '''object Bv impl Tw {
    val m: shared Mutex[D]
    val k: shared Mutex[D]
    readonly func one() { for i in range(3000) { self.m.lock().get().c.v += 1 } }
    readonly func other() { for i in range(3000) { self.k.lock().get().c.v += 1 } }
}
'''
BL = '''object Bl impl Tw {
    val ms: [shared Mutex[D]]
    readonly func one() { for i in range(3000) { self.ms[0].lock().get().c.v += 1 } }
    readonly func other() { for i in range(3000) { self.ms[1].lock().get().c.v += 1 } }
}
'''
BW = '''object Bw impl Tw {
    val a: Sv
    val b: Sv
    readonly func one() { self.a.put() }
    readonly func other() { self.b.put() }
}
'''

MADE = 'val b = shared Bx(D(c, 1))'          # `c` is named outside the lock
OWN = 'val b = shared Bx(D(shared Cell(0), 1))'
TWO = 'val b1 = shared Bx(D(c, 1))\nval b2 = shared Bx(D(c, 1))'
LOCK = 'val m = shared Mutex(D(c, 1))'
LOCKS = LOCK + '\nval k = shared Mutex(D(c, 1))'
READS = 'val t = spawn("t") { return rd(c) }'

REJECT, ACCEPT, OVER, GAPS = {}, {}, {}, {}
EVERY, UNMARKED = {}, {}                # refused, and accepted, with the checker off

MODES = {'every': ['off', 'on'], 'unmarked': ['off']}


def lines(*parts):
    return ''.join('    ' + l + '\n' for p in parts for l in p.split('\n'))


def program(head, *parts):
    return head + 'func main() {\n' + lines('val c = shared Cell(0)', *parts) + '}\n'


def beside(task, main, end=True):
    """`task` in a task, `main` beside it."""
    return f'val t = spawn("t") {{\n        {task}\n        println("done")\n        return 1\n    }}\n{main}' + (
        '\nprintln("{await t}")' if end else '')


def reader(name, setup, main, decls='', base=B):
    """A task reads the object by its name; `main` reaches it under the lock."""
    REJECT['reader.' + name] = program(base + decls, setup, READS, main, 'println("{await t}")')


def writer(name, setup, task, decls='', base=B):
    """The other way round: the task reaches it under the lock."""
    REJECT['writer.' + name] = program(base + decls, setup, beside(task, 'println("{rd(c)}")'))


def apart(name, setup, task, main, decls='', base=B, into=None):
    """Two locks around one object."""
    (REJECT if into is None else into)['apart.' + name] = program(base + decls, setup, beside(task, main))


def same(name, setup, task, main, decls='', base=B, into=None):
    """One lock, and no name outside it."""
    (ACCEPT if into is None else into)['same.' + name] = program(base + decls, setup, beside(task, main))


def ways():
    """Where the value with the lock in it is found."""
    reader('handle', MADE, 'b.put()')
    reader('argument', MADE, 'go(b)', 'func go(b: shared Bx) { b.put() }\n')
    reader('field', 'val a = App(shared Bx(D(c, 1)))', 'a.b.put()', APP)
    reader('field_handle', 'val a = shared App(shared Bx(D(c, 1)))', 'go(a)', APP + 'func go(a: shared App) { a.b.put() }\n')
    reader('field_kept', MADE + '\nval a = App(b)', 'a.b.put()', KEEP)
    reader('new_value', MADE, 'go(App(b))', APP + 'func go(a: App) { a.b.put() }\n')
    reader('list', 'val bs = [shared Bx(D(c, 1))]', 'bs[0].put()')
    reader('map', 'var bs = Map[Int, shared Bx]()\nbs.put(1, shared Bx(D(c, 1)))',
           'val z = bs.get(1)\nif z != null { z.put() }')
    reader('optional', 'val b: shared Bx? = shared Bx(D(c, 1))', 'if b != null { b.put() }')
    reader('weak', MADE + '\nval w = b.weak()', 'val u = w.shared()\nif u != null { u.put() }')
    reader('payload', 'val e = E.Some(shared Bx(D(c, 1)))', 'go(e)',
           'enum E { Some(shared Bx), None }\nfunc go(e: E) { match e { E.Some(b) -> { b.put() } E.None -> {} } }\n')
    reader('generic', 'val w = Wr[shared Bx](shared Bx(D(c, 1)))', 'w.x.put()', 'object Wr[T] { val x: T }\n')
    reader('global_mutex', 'gm.lock().set(shared Bx(D(c, 1)))', 'go()',
           'val gm: Mutex[shared Bx?] = Mutex(null)\nfunc go() {\n    val x = gm.lock().get()\n    if x != null { x.put() }\n}\n')
    reader('global_var', 'gb = shared Bx(D(c, 1))', 'go()',
           'var gb: shared Bx? = null\nfunc go() {\n    val x = gb\n    if x != null { x.put() }\n}\n')
    reader('global_val', 'gb.m.lock().set(D(c, 2))', 'go()',
           'val gb = shared Bx(D(shared Cell(0), 1))\nfunc go() { gb.put() }\n')
    reader('closure', MADE + '\nval f = func() { b.put() }', 'f()')
    reader('closure_given', MADE, 'run(func() { b.put() })', 'func run(f: func() -> Void) { f() }\n')
    REJECT['reader.defer'] = program(B, MADE + '\ndefer b.put()', 'spawn("t") { println("{rd(c)}") }')
    for kind in ('RWLock', 'shared Mutex'):
        text = BX.replace('Mutex(', kind + '(').replace('Mutex[', kind + '[')
        if kind == 'RWLock':
            text = text.replace('.lock()', '.write()')
        reader(kind.replace(' ', '_').lower(), MADE, 'b.put()', base=CELL + text)
    writer('handle', MADE, 'b.put()')
    writer('sent', MADE, TAKE, CHANNEL)
    REJECT['writer.sent'] = program(B + CHANNEL, MADE, beside(TAKE, 'ch.send(b)\nprintln("{rd(c)}")'))
    for name, start in (('started', 'go(b)'), ('service', 'val s = shared Srv(b)\ns.leave()')):
        REJECT['writer.' + name] = program(
            B + SERVICE + 'func go(b: shared Bx) { spawn("w") { b.put() return 0 } }\n', MADE, start, 'println("{rd(c)}")')


def guards():
    base = CELL + PUT
    reader('guard.temporary', LOCK, 'put(m.lock())', base=base)
    reader('guard.named', LOCK, 'if true {\n    val g = m.lock()\n    put(g)\n}', base=base)
    reader('guard.forwarded', LOCK, 'more(m.lock())', 'func more(g: MutexGuard[D]) { put(g) }\n', base)
    reader('guard.write', 'val m = RWLock(D(c, 1))', 'put(m.write())', base=base.replace('MutexGuard', 'RWWriteGuard'))
    reader('guard.method', LOCK + '\nval o = Op(1)', 'o.up(m.lock())',
           'object Op {\n    val n: Int\n    readonly func up(g: MutexGuard[D]) { for i in range(3000) { g.get().c.v += self.n } }\n}\n', base)
    writer('guard', LOCK, 'put(m.lock())', base=base)
    apart('guard.temporary', LOCKS, 'put(m.lock())', 'put(k.lock())', base=base)
    apart('guard.named', LOCKS, 'put(m.lock())', 'if true {\n    val g = k.lock()\n    put(g)\n}', base=base)
    REJECT['guard.parameter'] = (base + 'func f(g: MutexGuard[D], c: shared Cell) {\n' + lines(READS, 'put(g)', 'println("{await t}")') +
                                 '}\n' + program('', LOCK, 'f(m.lock(), c)'))
    # What the lock held ends under the guard, and its `drop` block writes.
    ends = CELL.replace('    val n: Int\n}', '    val n: Int\n' + DROPS + '}')
    reader('ends.guard', LOCK, 'put(m.lock())', 'func put(g: MutexGuard[D]) { g.set(D(shared Cell(1), 1)) }\n', ends)
    reader('ends.generic_guard', LOCK, 'put(m.lock(), D(shared Cell(1), 1))', 'func put[X](g: MutexGuard[X], v: X) { g.set(v) }\n', ends)
    box = 'object Bx {\n    val m: Mutex[D]\n    init(v: D) { self.m = Mutex(v) }\n    func put(v: D) {\n        val g = self.m.lock()\n        g.set(v)\n    }\n}\n'
    reader('ends.handle', MADE, 'b.put(D(shared Cell(1), 1))', box, ends)
    reader('ends.generic', 'val b = shared Bx[D](D(c, 1))', 'b.put(D(shared Cell(1), 1))',
           box.replace('object Bx', 'object Bx[T]').replace('[D]', '[T]').replace('v: D', 'v: T'), ends)
    reader('ends.in_place', MADE, 'b.m.lock().set(D(shared Cell(1), 1))', BX, ends)

    own = 'val m = shared Mutex(D(shared Cell(0), 1))'
    same('guard', own, 'put(m.lock())', 'put(m.lock())\nm.lock().get().c.v += 1', base=base)
    same('guard.lent', own, 'm.lock().get().c.v += 1',
         'if true {\n    val g = m.lock()\n    put(g)\n    g.get().c.v += 1\n    val x = g.get()\n    x.c.v += 1\n}', base=base)
    same('guard.read', 'val l = shared RWLock(D(shared Cell(0), 1))', 'println("{see(l.read())}")', 'println("{see(l.read())}")\nput(l.write())',
         'func see(g: RWReadGuard[D]) -> Int { return g.get().c.v }\n', base.replace('MutexGuard', 'RWWriteGuard'))
    ACCEPT['guard.new_object'] = (base + 'func f(g: MutexGuard[D]) {\n' + lines('val c = shared Cell(3)', READS, 'put(g)', 'println("{await t}")') +
                                  '}\n' + program('', own, 'f(m.lock())'))


def locks():
    """Which lock it is."""
    apart('two', TWO, 'b1.put()', 'b2.put()')
    apart('var', TWO + '\nvar b = b1\nb = b2', 'b1.put()', 'b.put()')
    apart('var_copied', TWO + '\nvar b = b1\nval d = b\nb = b2', 'd.put()', 'b.put()')
    apart('var_in_lambda', TWO + '\nvar b = b1\nval turn = func() { b = b2 }\nturn()', 'b1.put()', 'b.put()')
    apart('var_by_callee', TWO + '\nvar b = b1\nturn(b, b2)', 'b1.put()', 'b.put()', 'func turn(var x: shared Bx, y: shared Bx) { x = y }\n')
    apart('var_field', TWO + '\nval a = shared App(b1)\na.b = b2', 'b1.put()', 'a.b.put()', KEEP.replace('val b', 'var b'))
    apart('fields', TWO + '\nval a = App(b1)\nval e = App(b2)', 'a.b.put()', 'e.b.put()', APP)
    apart('fields_of_one', TWO + '\nval a = App(b1, b2)', 'a.b.put()', 'a.e.put()', PAIR)
    apart('field_by_init', TWO + '\nval a = App(b1, b2)', 'a.b.put()', 'b1.put()',
          'object App {\n    val b: shared Bx\n    init(x: shared Bx, y: shared Bx) { self.b = y }\n}\n')
    apart('tuple', TWO + '\nval (x, y) = (b1, b2)', 'x.put()', 'y.put()')
    apart('result', TWO, 'b1.put()', 'pick(b1, b2).put()', PICK)
    apart('result_named', TWO + '\nval z = pick(b1, b2)', 'b1.put()', 'z.put()', PICK)
    apart('past_the_lock', MADE + '\nval a = App(b, D(c, 1))', 'b.put()', 'go(a)',
          'object App {\n    val b: shared Bx\n    val d: D\n}\nfunc go(a: App) { for i in range(3000) { a.d.c.v += 1 } }\n')
    REJECT['apart.parameters'] = (B + 'func f(a: shared Bx, b: shared Bx) {\n' + lines(beside('a.put()', 'b.put()')) + '}\n' +
                                  program('', TWO, 'f(b1, b2)'))
    apart('two_in_one', 'val b = shared Bx(D(c, 1), D(c, 2))', 'b.one()', 'b.two()', base=CELL + '''object Bx {
    val m: Mutex[D]
    val k: Mutex[D]
    init(v: D, w: D) {
        self.m = Mutex(v)
        self.k = Mutex(w)
    }
    readonly func one() { for i in range(3000) { self.m.lock().get().c.v += 1 } }
    readonly func two() { for i in range(3000) { self.k.lock().get().c.v += 1 } }
}
''')
    apart('chain', 'val a = shared Nd(D(c, 1), null)\nval b = shared Nd(D(c, 1), a)', 'for i in range(3000) { b.last() }',
          'for i in range(3000) { b.one() }', base=CELL + '''object Nd {
    val m: Mutex[D]
    val next: shared Nd?
    init(v: D, n: shared Nd?) {
        self.m = Mutex(v)
        self.next = n
    }
    readonly func one() { self.m.lock().get().c.v += 1 }
    readonly func last() {
        val n = self.next
        if n != null { n.one() } else { self.one() }
    }
}
''')
    apart('held_in_a_lock', TWO + '\nval m = shared Mutex(b1)', 'go(m)', 'b2.put()',
          'func go(m: shared Mutex[shared Bx]) {\n    val x = m.lock().get()\n    x.put()\n}\n')
    # The lock a `drop` block takes is a field of the value that ends.
    apart('drop', LOCKS, 'val f = Fin(m)', 'if true { val f = Fin(k) }', base=CELL + FIN)
    same('drop', LOCK, 'val f = Fin(m)', 'if true { val f = Fin(m) }', base=CELL + FIN)
    for name, row in {'services': 'val s = shared Srv(b1)\nval r = shared Srv(b2)\ns.leave()\nr.leave()',
                      'turns': 'for i in range(8) parallel { if i % 2 == 0 { b1.put() } else { b2.put() } }',
                      'loop': 'val bs = [b1, b2]\nfor i in range(2) {\n    val b = bs[i]\n    b.put()\n    spawn("t") { b.put() }\n    b.put()\n}'}.items():
        REJECT['apart.' + name] = program(B + SERVICE, TWO, row)

    same('handle', OWN, 'b.put()', 'b.put()\nprintln("{b.get()}")')
    same('named_before', MADE, 'b.put()', 'b.put()')
    same('copy', OWN + '\nval d = b', 'd.put()', 'b.put()')
    same('copy_in_task', OWN, 'val d = b\n        d.put()', 'b.put()')
    same('var', OWN + '\nvar d = b', 'd.put()', 'b.put()')
    same('weak', OWN + '\nval w = b.weak()', 'val u = w.shared()\n        if u != null { u.put() }', 'b.put()')
    same('optional', OWN + '\nval o: shared Bx? = b', 'b.put()', 'if o != null { o.put() }')
    same('closure', OWN + '\nval f = func() { b.put() }', 'f()', 'f()\nb.put()')
    same('argument', OWN, 'go(b)', 'go(b)\nb.put()', 'func go(b: shared Bx) { b.put() }\n')
    same('field', OWN + '\nval a = shared App(b)', 'a.b.put()', 'b.put()\ngo(a)\na.b.m.lock().get().c.v += 1',
         APP + 'func go(a: shared App) { a.b.put() }\n')
    same('field_named', OWN + '\nval a = App(b)\nval z = a.b', 'z.put()', 'a.b.put()\nb.put()', APP)
    same('field_kept', OWN + '\nval a = App(b)\nval z = a.b', 'z.put()', 'a.b.put()', KEEP)
    same('global', 'gb.put()', 'gb.put()', 'gb.put()\ngo()', 'val gb = shared Bx(D(shared Cell(0), 1))\nfunc go() { gb.put() }\n')
    same('two_of_their_own', OWN + '\n' + OWN.replace('val b', 'val d'), 'b.put()', 'd.put()')
    text = BX.replace('Mutex', 'RWLock').replace('val g = self.m.lock()', 'val g = self.m.read()').replace('.lock()', '.write()')
    same('read_lock', OWN, 'for i in range(3000) { println("{b.get()}") }', 'b.put()\nprintln("{b.get()}")', base=CELL + text)
    ACCEPT['same.self'] = program(B.replace('    readonly func put()', BOTH + '    readonly func put()'), OWN, 'b.both()')
    ACCEPT['same.workers'] = program(B, OWN, 'for i in range(4) { spawn("w") { b.put() } }\nb.put()')
    ACCEPT['same.turns'] = program(B, OWN, 'for i in range(8) parallel { b.put() }')
    ACCEPT['same.started'] = program(B + 'func go(b: shared Bx) { spawn("w") { b.put() return 0 } }\n', OWN, 'go(b)\nb.put()')
    ACCEPT['same.service'] = program(B + SERVICE, 'val s = shared Srv(shared Bx(D(shared Cell(0), 1)))\nval t = s.start()\n'
                                     'println("{s.stat()}")\nprintln("{await t}")')
    ACCEPT['same.service_left'] = program(B + SERVICE, OWN, 'val s = shared Srv(b)\ns.leave()\nprintln("{s.stat()}")\ns.b.put()')
    ACCEPT['same.service_two'] = program(B + SERVICE, *(f'val {s} = shared Srv(shared Bx(D(shared Cell(0), 1)))\n{s}.leave()' for s in 'sr'))


FIN = 'object Fin {\n    val m: shared Mutex[D]\n    drop { for i in range(3000) { self.m.lock().get().c.v += 1 } }\n}\n'
PUT_M = 'for i in range(20000) { m.lock().get().c.v += 1 }'
MK = 'val m = shared Mutex(D(c, 1))\nval k = shared Mutex(D(c, 1))'
MO = 'val m = shared Mutex(D(shared Cell(0), 1))'


def parts():
    """The block of a part of a value takes the lock of that part, not a lock
    of the whole value that has the same field name."""
    base = CELL + FIN
    for name, typ, made in (('field', 'Fin', 'Fin({})'), ('handle', 'shared Fin', 'shared Fin({})'),
                            ('optional', 'Fin?', 'Fin({})'), ('list', '[Fin]', '[Fin({})]')):
        out = 'object Out {\n    val m: shared Mutex[D]\n    val f: %s\n}\n' % typ
        ends = 'if true { val o = Out(m, %s) }'
        apart('part.' + name, MK, PUT_M, ends % made.format('k'), out, base)
        if name in ('field', 'optional'):
            same('part.' + name, MO, PUT_M, ends % made.format('m'), out, base, into=OVER)
    out = 'object Out {\n    val m: shared Mutex[D]\n    val f: Fin\n}\n'
    apart('part.copy', MK + '\nval o = Out(m, Fin(k))', PUT_M, 'val z = o\nprintln("{z.f.m.lock().get().n}")', out,
          CELL + FIN.replace('drop', 'copy'))
    REJECT['apart.part.two'] = program(
        base + 'object Two {\n    val a: Fin\n    val b: Fin\n}\n', MK, 'val o = Two(Fin(m), Fin(k))',
        'for i in range(4) { spawn("t") { println("{o.a.m.lock().get().n}") } }')
    copies = 'for i in range(3) parallel { val z = o\n    println("{z.m.lock().get().n}") }'
    ACCEPT['same.copy_drops'] = program(base, MO, 'val o = Fin(m)', copies)
    UNMARKED['turn_copy_drops'] = ACCEPT['same.copy_drops']


def pools():
    """A lock taken out of what another lock holds is used with that one
    released."""
    take = 'func go(m: shared Mutex[%s]%s) {\n    for i in range(20000) {\n        val x = m.lock().get()%s\n        x.lock().get().c.v += 1\n    }\n}\n'
    inner = 'shared Mutex(D(c, 1))'
    lists = take % ('[shared Mutex[D]]', ', k: Int', '[k]')
    apart('pool.function', f'val m = shared Mutex([{inner}, {inner}])', 'go(m, 0)', 'go(m, 1)', lists, CELL)
    apart('pool.swapped', f'val m = shared Mutex({inner})\nval k = {inner}', 'go(m)', 'm.lock().set(k)\ngo(m)',
          take % ('shared Mutex[D]', '', ''), CELL)
    for name, lock in (('field', 'Mutex'), ('field_handle', 'shared Mutex')):
        pool = f'object Locks {{\n    val m: {lock}[[shared Mutex[D]]]\n    init(a: shared Mutex[D], b: shared Mutex[D]) {{ self.m = {lock}([a, b]) }}\n' \
               '    readonly func put(k: Int) {\n        val x = self.m.lock().get()[k]\n        for i in range(20000) { x.lock().get().c.v += 1 }\n    }\n}\n'
        apart('pool.' + name, f'{MK}\nval s = shared Locks(m, k)', 's.put(0)', 's.put(1)', pool, CELL)
    apart('pool.object', f'val m = shared Mutex(P(shared Cell(0), {inner}))\nval k = {inner}', 'go(m)',
          'm.lock().set(P(shared Cell(0), k))\ngo(m)', 'object P {\n    val c: shared Cell\n    val m: shared Mutex[D]\n}\n' + take % ('P', '', '.m'), CELL)
    own = 'shared Mutex(D(shared Cell(0), 1))'
    same('pool', f'val m = shared Mutex([{own}, {own}])', 'go(m, 0)', 'go(m, 1)', lists, CELL, into=OVER)


def read_guards():
    """Two readers hold an `RWLock` at once: the locks inside it order them,
    and it does not."""
    tab = 'object Tab {\n    var n: Int\n    val a: Mutex[D]\n    init(x: D) {\n        self.n = 0\n        self.a = Mutex(x)\n    }\n' \
          '    readonly func put() { self.a.lock().get().c.v += 1 }\n}\nobject H {\n    val x: shared Tab\n    val y: shared Tab\n}\n'
    go = 'func g%s(l: shared RWLock[H]) { for i in range(10000) { l.read().get().%s.put() } }\n'
    setup = 'val s = shared RWLock(H(shared Tab(D(c, 1)), shared Tab(D(c, 1))))'
    apart('read_guards', setup, 'ga(s)', 'gb(s)', tab + go % ('a', 'x') + go % ('b', 'y'), CELL)
    given = 'func g%s(g: RWReadGuard[H]) { for i in range(10000) { g.get().%s.put() } }\n'
    apart('read_guards_given', setup, 'ga(s.read())', 'gb(s.read())', tab + given % ('a', 'x') + given % ('b', 'y'), CELL)


def channels():
    """A function that takes the lock from a channel."""


def items():
    """A function takes the lock from a channel (#3707)."""
    ch = 'val q = Channel[shared Bx](4)'
    sent = MADE + '\n' + ch + '\nq.send(b)'
    use = 'val x = q.recv()\n    x.put()'
    go = 'func go(q: Channel[shared Bx]) {\n    ' + use + '\n}\n'
    # (A channel has one owner, and a handle to it as many names as one likes.)
    hsent = MADE + '\nval q = shared Channel[shared Bx](4)\nq.send(b)'
    app = 'object App {\n    val q: shared Channel[shared Bx]\n    readonly func go() {\n        val x = self.q.recv()\n        x.put()\n    }\n}\n'

    def row(name, setup, call, decls=''):
        """`call` takes and uses the lock, on either side of a task."""
        reader('items.' + name, setup, call, decls)
        REJECT['items.task.' + name] = program(B + decls, setup, beside(call.replace('\n', '\n        '), 'println("{rd(c)}")'))
    row('given', sent, 'go(q)', go)
    row('mutex', LOCK + '\nval q = Channel[shared Mutex[D]](4)\nq.send(m)', 'go(q)',
        'func go(q: Channel[shared Mutex[D]]) {\n    val x = q.recv()\n    for i in range(10000) { x.lock().get().c.v += 1 }\n}\n')
    row('in_place', sent, 'go(q)', 'func go(q: Channel[shared Bx]) { q.recv().put() }\n')
    row('or_stop', sent, 'go(q)', 'func go(q: Channel[shared Bx]) {\n    val x = q.recv_or_stop()\n    if x != null { x.put() }\n}\n')
    row('next', sent, 'go(q)', 'func go(q: Channel[shared Bx]) {\n    val x = q.next()\n    if x != null { x.put() }\n}\n')
    row('handle', MADE + '\nval q = shared Channel[shared Bx](4)\nq.send(b)', 'go(q)', go.replace('q: Channel', 'q: shared Channel'))
    row('further', sent, 'on(q)', go + 'func on(q: Channel[shared Bx]) { go(q) }\n')
    row('recursive', sent, 'on(q, 2)', 'func on(q: Channel[shared Bx], n: Int) {\n    if n > 0 { on(q, n - 1) } else {\n        ' + use.replace('\n', '\n    ') + '\n    }\n}\n')
    row('second_name', hsent, 'go(q)', 'func go(q: shared Channel[shared Bx]) {\n    val p = q\n    val x = p.recv()\n    x.put()\n}\n')
    row('field', hsent + '\nval a = App(q)', 'a.go()', app)
    row('field_given', hsent + '\nval a = App(q)', 'go(a)', app + 'func go(a: App) {\n    val x = a.q.recv()\n    x.put()\n}\n')
    row('list', hsent + '\nval qs = [q]', 'go(qs)', 'func go(qs: [shared Channel[shared Bx]]) {\n    for q in qs {\n        ' + use.replace('\n', '\n    ') + '\n    }\n}\n')
    row('lambda_in_it', sent, 'go(q)', 'func go(q: Channel[shared Bx]) {\n    val f = func() {\n        ' + use.replace('\n', '\n    ') + '\n    }\n    f()\n}\n')
    row('closure', sent + '\nval f = func() { go(q) }', 'f()', go)
    row('function_given', sent, 'on(go, q)', go + 'func on(f: func(Channel[shared Bx]) -> Void, q: Channel[shared Bx]) { f(q) }\n')
    row('kept', sent, 'go(q)', 'func go(q: Channel[shared Bx]) {\n    var xs: [shared Bx] = []\n    xs.push(q.recv())\n    for x in xs { x.put() }\n}\n')
    row('sent_by_a_call', MADE + '\n' + ch + '\nsub(q, b)', 'go(q)', go + 'func sub(q: Channel[shared Bx], b: shared Bx) { q.send(b) }\n')
    row('generic', sent, 'go(q)', 'func take[T](q: Channel[T]) -> T { return q.recv() }\nfunc go(q: Channel[shared Bx]) {\n    val x = take(q)\n    x.put()\n}\n')
    row('parameters', sent + '\nval p = Channel[shared Bx](4)', 'go(p, q)', 'func go(p: Channel[shared Bx], q: Channel[shared Bx]) {\n    ' + use + '\n    p.send(x)\n}\n')
    row('interface', hsent + '\nval r: Run = App(q)', 'go(r)', 'interface Run { readonly func go() }\n' + app.replace('object App', 'object App impl Run') + 'func go(r: Run) { r.go() }\n')
    glob = 'val gq = Channel[shared Bx](4)\n'
    row('global', MADE + '\ngq.send(b)', 'go()', glob + 'func go() {\n    val x = gq.recv()\n    x.put()\n}\n')
    row('global_further', MADE + '\ngq.send(b)', 'on()', glob + 'func go() {\n    val x = gq.recv()\n    x.put()\n}\nfunc on() { go() }\n')
    # A function value takes it from the global one: nothing at the call names the
    # channel, nor, in a field, a list or a global, the function.
    made, take = MADE + '\ngq.send(b)', glob + 'func go() { gq.recv().put() }\n'
    on = 'func on(f: func() -> Void) { f() }\n'
    row('value_named', made + '\nval f = go', 'f()', take)
    row('value_given', made, 'on(go)', take + on)
    row('value_given_further', made, 'far(go)', take + on + 'func far(f: func() -> Void) { on(f) }\n')
    row('value_lambda', made, 'on(func() { go() })', take + on)
    row('value_returned', made + '\nval f = mk()', 'f()', take + 'func mk() -> threadsafe func() -> Void { return go }\n')
    row('value_field', made + '\nval h = Hold(go)', 'h.f()', take + 'object Hold { val f: threadsafe func() -> Void }\n')
    row('value_method', made + '\nval h = Hold(go)', 'h.run()', take + 'object Hold {\n    val f: threadsafe func() -> Void\n    readonly func run() { self.f() }\n}\n')
    row('value_list', made + '\nval fs: [threadsafe func() -> Void] = [go]', 'for f in fs { f() }', take)
    row('value_global', made, 'kept()', take + 'val kept: threadsafe func() -> Void = go\n')
    # An `init` takes through what it stored.
    wk = 'object Wk {\n    val n: Int\n    val q: shared Channel[shared Bx]\n    init(q: shared Channel[shared Bx]) {\n        self.n = 1\n        self.q = q\n%s    }\n%s}\n'
    build = 'val w = Wk(q)\nprintln("{w.n}")'
    row('init_field', hsent, build, wk % ('        self.q.recv().put()\n', ''))
    row('init_method', hsent, build, wk % ('        self.go()\n', '    func go() { self.q.recv().put() }\n'))
    row('init_second_name', hsent, build, wk % ('        val p = self.q\n        p.recv().put()\n', ''))
    row('init_shared', hsent, build.replace('Wk(q)', 'shared Wk(q)'), wk % ('        self.q.recv().put()\n', ''))
    row('init_further', hsent, 'mkw(q)', wk % ('        self.q.recv().put()\n', '') + 'func mkw(q: shared Channel[shared Bx]) {\n    ' + build.replace('\n', '\n    ') + '\n}\n')
    # A `drop` block does, where a value ends in a function that is called.
    end = '    drop { self.q.recv().put() }\n'
    ends = 'func mkw(q: shared Channel[shared Bx]) {\n    %s\n}\n'
    row('drop', hsent, 'mkw(q)', wk % ('', end) + ends % build.replace('\n', '\n    '))
    row('drop_replaced', hsent, 'mkw(q)', wk % ('', end) + ends % 'var w: Wk? = Wk(q)\n    w = null')
    dg = 'object Dg {\n    val n: Int\n    drop { %s }\n}\nfunc mkd() {\n    val w = Dg(1)\n    println("{w.n}")\n}\n'
    row('drop_global', made, 'mkd()', glob + dg % 'gq.recv().put()')
    row('drop_global_further', made, 'mkd()', take + dg % 'go()')
    row('drop_global_in_view', made, 'if true {\n    val w = Dg(1)\n    println("{w.n}")\n}', glob + dg % 'gq.recv().put()')
    row('drop_runs_a_value', made, 'mkd()', take + 'object Dg {\n    val f: threadsafe func() -> Void\n    readonly func n() -> Int { return 1 }\n    drop { self.f() }\n}\nfunc mkd() {\n    val w = Dg(go)\n    println("{w.n()}")\n}\n')
    row('drop_runs_a_value_in_view', made, 'if true {\n    val w = Dg(go)\n    println("{w.n()}")\n}', take + 'object Dg {\n    val f: threadsafe func() -> Void\n    readonly func n() -> Int { return 1 }\n    drop { self.f() }\n}\n')
    row('drop_in_a_value', made + '\nval h = Hold(func() { mkd() })', 'h.f()', take + dg % 'go()' + 'object Hold { val f: threadsafe func() -> Void }\n')
    # The callee leaves the task that takes it.
    REJECT['items.left_running'] = program(B + 'func go(q: Channel[shared Bx]) { spawn("w") {\n    ' + use + '\n} }\n', sent, 'go(q)', 'println("{rd(c)}")')
    # Two locks, each taken from the channel by a function.
    REJECT['items.two_locks'] = program(B + go, TWO, ch, 'q.send(b1)', 'q.send(b2)', 'for i in range(2) { spawn("w") { go(q) } }')
    REJECT['items.two_locks_apart'] = program(B + go, TWO, ch, 'q.send(b2)', beside('b1.put()', 'go(q)'))

    # What is new on the channel meets nobody: a pool of workers.
    job = 'object Job {\n    val m: Mutex[D]\n    init() { self.m = Mutex(D(shared Cell(0), 1)) }\n' + BX.split('init(v: D) { self.m = Mutex(v) }\n')[1]
    work = 'func work(q: Channel[shared Job]) {\n    val x = q.recv()\n    x.put()\n}\n'
    jobs, pool = 'val q = Channel[shared Job](4)', 'for i in range(2) { spawn("w") { work(q) } }'
    new = 'for i in range(2) { q.send(shared Job()) }'

    def fine(name, *parts, decls='', into=None):
        (ACCEPT if into is None else into)['items.' + name] = program(CELL + job + decls, *parts)
    sub = 'func sub(q: Channel[shared Job]) { q.send(shared Job()) }\n'
    fine('pool', jobs, pool, new, decls=work)
    fine('pool_filled_by_a_call', jobs, pool, 'sub(q)\nsub(q)', decls=work + sub)
    fine('pool_named_job', jobs, pool, 'for i in range(2) {\n    val j = shared Job()\n    q.send(j)\n}', decls=work)
    fine('pool_job_used_after', jobs, pool, 'for i in range(2) {\n    val j = shared Job()\n    q.send(j)\n    println("{j.get() >= 0}")\n}', decls=work)
    fine('pool_submit', jobs, pool, 'for i in range(2) { sub(q, shared Job()) }', decls=work + 'func sub(q: Channel[shared Job], j: shared Job) { q.send(j) }\n')
    fine('pool_in_a_loop', jobs, 'val done = Channel[Int](4)\nfor i in range(2) { spawn("w") { work(q, done) } }', new, 'println("{done.recv() + done.recv()}")',
         decls='func work(q: Channel[shared Job], done: Channel[Int]) {\n    while true {\n        val x = q.recv()\n        x.put()\n        done.send(x.get() - x.get())\n    }\n}\n')
    fine('pool_or_stop', jobs, pool, new, decls='func work(q: Channel[shared Job]) {\n    while true {\n        val x = q.recv_or_stop()\n        if x == null { break }\n        x.put()\n    }\n}\n')
    until = 'func work(q: Channel[shared Job]) {\n    while true {\n        val x = q.next()\n        if x == null { break }\n        x.put()\n    }\n}\n'
    fine('pool_closed', jobs, pool, new, 'q.close()', decls=until)
    fine('pool_closed_by_a_call', jobs, pool, 'feed(q)', decls=until + 'func feed(q: Channel[shared Job]) {\n    for i in range(2) { q.send(shared Job()) }\n    q.close()\n}\n')
    fine('pipeline', jobs + '\nval p = Channel[shared Job](4)', 'for i in range(2) { spawn("w") { work(q, p) } }', new, 'println("{p.recv().get() >= 0}")',
         decls='func work(q: Channel[shared Job], p: Channel[shared Job]) {\n    val x = q.recv()\n    x.put()\n    p.send(x)\n}\n')
    # A function hands the item on, or sends what it is given; a job goes back on
    # its channel; and the jobs are kept in a list too.
    nxt = 'func next(q: Channel[shared Job]) -> shared Job { return q.recv() }\n'
    worker = 'func work(q: Channel[shared Job]) {\n    val x = next(q)\n    x.put()\n}\n'
    give = 'func sub(q: Channel[shared Job], j: shared Job) { q.send(j) }\n'
    fine('pool_next', jobs, pool, new, decls=nxt + worker)
    fine('pool_next_named', jobs, pool, new, decls=nxt.replace('return q.recv()', '\n    val x = q.recv()\n    x.put()\n    return x\n') + worker)
    fine('pool_next_twice', jobs, pool, new, decls=nxt + 'func far(q: Channel[shared Job]) -> shared Job { return next(q) }\n' + worker.replace('next', 'far'))
    fine('pool_submit_named', jobs, pool, 'for i in range(2) {\n    val j = shared Job()\n    sub(q, j)\n    println("{j.get() >= 0}")\n}', decls=work + give)
    fine('pool_retry', jobs, pool, new, decls=work.replace('x.put()\n', 'x.put()\n    if x.get() < 0 { q.send(x) }\n'))
    fine('pool_list', jobs, 'val js = [shared Job(), shared Job()]', pool, 'for j in js { q.send(j) }\nfor j in js { println("{j.get() >= 0}") }', decls=work)
    fine('pool_list_filled', jobs, 'var js: [shared Job] = []', pool,
         'for i in range(2) {\n    val j = shared Job()\n    js.push(j)\n    q.send(j)\n}\nfor j in js { println("{j.get() >= 0}") }', decls=work)
    fine('pool_list_made', jobs, 'val js = mk(2)', pool, 'for j in js { q.send(j) }',
         decls=work + 'func mk(n: Int) -> [shared Job] {\n    var js: [shared Job] = []\n    for i in range(n) { js.push(shared Job()) }\n    return js\n}\n')
    fine('pool_two_locks', 'val q = Channel[shared Two](4)', pool, 'for i in range(2) {\n    val j = shared Two()\n    q.send(j)\n}',
         decls='object Two {\n    val m: Mutex[D]\n    val k: Mutex[D]\n    init() {\n        self.m = Mutex(D(shared Cell(0), 1))\n        self.k = Mutex(D(shared Cell(0), 1))\n    }\n'
         '    readonly func put() {\n        self.m.lock().get().c.v += 1\n        self.k.lock().get().c.v += 1\n    }\n}\nfunc work(q: Channel[shared Two]) {\n    val x = q.recv()\n    x.put()\n}\n')
    fine('pool_list_given', jobs, 'val js = [shared Job(), shared Job()]', pool, 'for j in js { q.send(j) }\nprintln("{total(js) >= 0}")',
         decls=work + 'func total(js: [shared Job]) -> Int {\n    var s = 0\n    for j in js { s += j.get() }\n    return s\n}\n')
    fine('pipeline_kept', jobs + '\nval p = Channel[shared Job](4)', 'for i in range(2) { spawn("w") { work(q, p) } }', new,
         'var xs: [shared Job] = []\nfor i in range(2) { xs.push(p.recv()) }\nfor x in xs { println("{x.get() >= 0}") }',
         decls='func work(q: Channel[shared Job], p: Channel[shared Job]) {\n    val x = q.recv()\n    x.put()\n    p.send(x)\n}\n')
    # Beside a pool over a global channel, a function value that has nothing to do with it.
    hand = 'val gj = shared Channel[shared Job](4)\nfunc work() { gj.recv().put() }\nfunc hi() { println("hi") }\nobject Hold { val f: threadsafe func() -> Void }\nfunc on(f: func() -> Void) { f() }\n'
    for name, call in (('field', 'val h = Hold(hi)\nh.f()'), ('list', 'for f in [hi, hi] { f() }'), ('sends', 'on(func() { gj.send(shared Job()) })')):
        fine('value_beside_' + name, 'spawn("w") { work() }\ngj.send(shared Job())', call, decls=hand)
    # The same, but for one step: then two locks lead to one object.
    jx = 'object Job {\n    val m: Mutex[D]\n    init(v: D) { self.m = Mutex(v) }\n' + BX.split('init(v: D) { self.m = Mutex(v) }\n')[1]

    def loose(name, *parts, decls=''):
        REJECT['items.loose.' + name] = program(CELL + jx + decls, *parts)
    mine = 'shared Job(D(c, 1))'
    loose('next', jobs, pool, f'for i in range(2) {{ q.send({mine}) }}', decls=nxt + worker)
    loose('next_kept', jobs, 'val ks = Channel[shared Cell](4)', 'for i in range(2) { spawn("w") { work(q, ks) } }',
          'q.send(shared Job(D(shared Cell(0), 1)))\nprintln("{rd(ks.recv())}")',
          decls=nxt + 'func work(q: Channel[shared Job], ks: Channel[shared Cell]) {\n    val x = next(q)\n    ks.send(x.m.lock().get().c)\n    x.put()\n}\n')
    loose('closed', jobs, pool, f'for i in range(2) {{ q.send({mine}) }}\nq.close()', decls=until)
    loose('submit', jobs, pool, f'for i in range(2) {{\n    val j = {mine}\n    sub(q, j)\n}}', decls=work + give)
    loose('submit_other', jobs, pool, 'val u = shared Job(D(shared Cell(0), 1))\nfor i in range(2) { sub(q, u) }',
          decls=work + 'func sub(q: Channel[shared Job], j: shared Job) { q.send(shared Job(D(j.m.lock().get().c, 1))) }\n')
    # A function links two of a list, or makes two that are linked.
    two = 'val js = [shared Job(D(shared Cell(0), 1)), shared Job(D(shared Cell(0), 1))]'
    link = 'func link(js: [shared Job]) {\n    val z = shared Cell(0)\n    for j in js { j.m.lock().set(D(z, 1)) }\n}\n'
    loose('list_linked', jobs, two, 'link(js)', pool, 'for j in js { q.send(j) }', decls=work + link)
    loose('list_linked_by_index', jobs, two, 'link(js)', pool, 'for j in js { q.send(j) }',
          decls=work + 'func link(js: [shared Job]) {\n    val z = shared Cell(0)\n    js[0].m.lock().set(D(z, 1))\n    js[1].m.lock().set(D(z, 1))\n}\n')
    loose('list_made', jobs, 'val js = mk()', pool, 'for j in js { q.send(j) }',
          decls=work + 'func mk() -> [shared Job] {\n    val z = shared Cell(0)\n    return [shared Job(D(z, 1)), shared Job(D(z, 1))]\n}\n')
    loose('list_made_inside', jobs, 'val js = [mk()]', pool, 'for ks in js { for j in ks { q.send(j) } }',
          decls=work + 'func mk() -> [shared Job] {\n    val z = shared Cell(0)\n    return [shared Job(D(z, 1)), shared Job(D(z, 1))]\n}\n')
    loose('list_made_pushed', jobs, 'var js: [[shared Job]] = []\njs.push(mk())', pool, 'for ks in js { for j in ks { q.send(j) } }',
          decls=work + 'func mk() -> [shared Job] {\n    val z = shared Cell(0)\n    return [shared Job(D(z, 1)), shared Job(D(z, 1))]\n}\n')
    # Two jobs are sent twice; who makes the channel links them, taken from it or from another.
    twice = 'val a = shared Job(D(shared Cell(0), 1))\nval b = shared Job(D(shared Cell(0), 1))'
    set_ = 'func put_in(j: shared Job, c: shared Cell) { j.m.lock().set(D(c, 1)) }\n'
    all_ = 'q.send(a)\nq.send(b)\n'
    loose('owner_takes', jobs, twice, all_ + all_ + 'for i in range(2) { put_in(q.recv(), c) }', pool, decls=work + set_)
    loose('owner_takes_next', jobs, twice, all_ + all_ + 'for i in range(2) {\n    val x = next(q)\n    put_in(x, c)\n}', pool, decls=nxt + work + set_)
    loose('two_channels', jobs, 'val p = Channel[shared Job](4)', twice, all_ + all_.replace('q.', 'p.') + 'for i in range(2) { put_in(p.recv(), c) }', pool, decls=work + set_)
    loose('two_channels_given', jobs, 'val p = Channel[shared Job](4)', twice, 'both(q, p, a)\nboth(q, p, b)\nfor i in range(2) { put_in(p.recv(), c) }', pool,
          decls=work + set_ + 'func both(q: Channel[shared Job], p: Channel[shared Job], j: shared Job) {\n    q.send(j)\n    p.send(j)\n}\n')
    # (Each has no name here, and the function sends it twice.)
    stash = 'func stash(q: Channel[shared Job], p: Channel[shared Job]) { both(q, p, shared Job(D(shared Cell(0), 1))) }\n'
    each = 'func both(q: Channel[shared Job], p: Channel[shared Job], j: shared Job) {\n    q.send(j)\n    p.send(j)\n}\n'
    for name, call in (('unnamed', 'both(q, p, shared Job(D(shared Cell(0), 1)))'), ('unnamed_further', 'stash(q, p)')):
        loose('two_channels_' + name, jobs, 'val p = Channel[shared Job](4)', call + '\n' + call + '\nfor i in range(2) { put_in(p.recv(), c) }', pool,
              decls=work + set_ + each + stash)
    # A function moves them there, under another name.
    for name, move in (('list', 'var js: [shared Job] = []\n    for i in range(2) { js.push(a.recv()) }\n    for j in js { b.send(j) }'),
                       ('alias', 'for i in range(2) {\n        val x = a.recv()\n        val y = x\n        b.send(y)\n    }')):
        loose('two_channels_' + name, jobs, 'val p = Channel[shared Job](4)', twice, all_ + all_ + 'mv(q, p)\nwl(p, c)\nwl(p, c)', pool,
              decls=work + set_ + 'func wl(p: Channel[shared Job], c: shared Cell) {\n    val x = p.recv()\n    put_in(x, c)\n}\nfunc mv(a: Channel[shared Job], b: Channel[shared Job]) {\n    ' + move + '\n}\n')
    loose('two_channels_given_alias', jobs, 'val p = Channel[shared Job](4)', twice, 'both(q, p, a)\nboth(q, p, b)\nfor i in range(2) { put_in(p.recv(), c) }', pool,
          decls=work + set_ + 'func both(q: Channel[shared Job], p: Channel[shared Job], j: shared Job) {\n    q.send(j)\n    val y = j\n    p.send(y)\n}\n')
    # One job has two locks around one object.
    pair = 'object Two {\n    val m: Mutex[D]\n    val k: Mutex[D]\n    init() {\n        val z = shared Cell(0)\n        self.m = Mutex(D(z, 1))\n        self.k = Mutex(D(z, 1))\n    }\n' \
        + ''.join('    readonly func %s() { for i in range(10000) { self.%s.lock().get().c.v += 1 } }\n' % x for x in (('one', 'm'), ('two', 'k'))) + '}\n'
    loose('two_locks_in_one', 'val q = Channel[shared Two](4)', 'spawn("a") { wa(q) }\nspawn("b") { wb(q) }', 'val p = shared Two()\nq.send(p)\nq.send(p)',
          decls=pair + ''.join('func w%s(q: Channel[shared Two]) {\n    val x = q.recv()\n    x.%s()\n}\n' % x for x in (('a', 'one'), ('b', 'two'))))
    loose('two_locks_in_one_given', 'val q = Channel[shared Two](4)', 'spawn("a") { wa(q) }\nspawn("b") { wb(q) }', 'twice(q, shared Two())',
          decls=pair + 'func twice(q: Channel[shared Two], p: shared Two) {\n    q.send(p)\n    q.send(p)\n}\n' +
          ''.join('func w%s(q: Channel[shared Two]) {\n    val x = q.recv()\n    x.%s()\n}\n' % x for x in (('a', 'one'), ('b', 'two'))))
    loose('list', jobs, f'val js = [{mine}, {mine}]', pool, 'for j in js { q.send(j) }', decls=work)
    loose('list_filled', jobs, 'var js: [shared Job] = []', pool,
          f'for i in range(2) {{\n    val j = {mine}\n    js.push(j)\n    q.send(j)\n}}', decls=work)
    loose('list_mixed', jobs, f'val u = {mine}\nval w = {mine}\nvar js: [shared Job] = []\njs.push(u)\njs.push(w)', pool, 'for j in js { q.send(j) }', decls=work)
    loose('retry', jobs, pool, 'q.send(shared Job(D(shared Cell(0), 1)))',
          decls=work.replace('x.put()\n', 'q.send(shared Job(D(x.m.lock().get().c, 1)))\n    x.put()\n'))
    loose('retry_other', jobs, 'val p = Channel[shared Job](4)', f'p.send({mine})\np.send({mine})', pool,
          'for i in range(2) {\n    val x = p.recv()\n    q.send(x)\n}', decls=work)
    fine('pool_mutex', 'val q = Channel[shared Mutex[D]](4)', 'for i in range(2) { spawn("w") { work(q) } }', 'for i in range(2) { q.send(shared Mutex(D(shared Cell(0), 1))) }',
         decls='func work(q: Channel[shared Mutex[D]]) {\n    val x = q.recv()\n    for i in range(3000) { x.lock().get().c.v += 1 }\n}\n')
    fine('one_worker', jobs, 'spawn("w") {\n    while true {\n        val x = q.recv()\n        x.put()\n    }\n}', 'sub(q)\nsub(q)', decls=sub)
    fine('one_worker_named', jobs, 'spawn("w") {\n    val x = q.recv()\n    x.put()\n}', 'sub(q)', decls='func sub(q: Channel[shared Job]) {\n    val j = shared Job()\n    j.put()\n    q.send(j)\n}\n')
    ACCEPT['items.only_sends'] = program(B + 'func sub(q: Channel[shared Bx]) { q.send(shared Bx(D(shared Cell(0), 1))) }\n', ch, READS, 'sub(q)', 'println("{await t}")')
    # (The function is given the value too, and might use it.)
    OVER['items.sends_that_one'] = program(B + 'func sub(q: Channel[shared Bx], b: shared Bx) { q.send(b) }\n', MADE, ch, READS, 'sub(q, b)', 'println("{await t}")')
    ACCEPT['items.ended'] = program(B + go, sent, READS, 'println("{await t}")', 'go(q)')
    ACCEPT['items.numbers'] = program(CELL + 'func go(q: Channel[Int]) -> Int { return q.recv() }\n', 'val q = Channel[Int](1)', 'q.send(1)', READS, 'println("{go(q)}")', 'println("{await t}")')
    # The channel is a parameter, a field or a global, or carries functions:
    # nothing shows what it carries,
    # and `recv` in the body of the task is refused too.
    fine('pool_of_a_parameter', jobs, 'st(q)', new, decls=work + 'func st(q: Channel[shared Job]) { ' + pool + ' }\n', into=OVER)
    fine('pool_of_a_field', 'val p = shared Crew()\np.start()\nfor i in range(2) { p.submit() }',
         decls=work.replace('q: Channel', 'q: shared Channel') + 'object Crew {\n    val q: shared Channel[shared Job]\n    init() { self.q = shared Channel[shared Job](4) }\n'
         '    func start() {\n        for i in range(2) {\n            val q = self.q\n            spawn("w") { work(q) }\n        }\n    }\n    func submit() { self.q.send(shared Job()) }\n}\n', into=OVER)
    fine('pool_of_functions', 'val q = Channel[threadsafe func() -> Void](4)', pool, 'val m = shared Mutex(D(shared Cell(0), 1))',
         'for i in range(2) { q.send(func() { for k in range(300) { m.lock().get().c.v += 1 } }) }',
         decls='func work(q: Channel[threadsafe func() -> Void]) {\n    val f = q.recv()\n    f()\n}\n', into=OVER)
    fine('pool_of_a_global', 'for i in range(2) { spawn("w") { work() } }', 'for i in range(2) { gj.send(shared Job()) }',
         decls='val gj = Channel[shared Job](4)\nfunc work() {\n    val x = gj.recv()\n    x.put()\n}\n', into=OVER)


def names():
    """Other names of one lock."""
    same('tuple', 'val (b, n) = mk()', 'b.put()', 'b.put()\nprintln("{n}")',
         'func mk() -> (shared Bx, Int) { return (shared Bx(D(shared Cell(0), 1)), 1) }\n')
    enum = 'enum M { Db(shared Bx), No }\n'
    hit = 'func hit(m: M) { match m { M.Db(s) -> { s.put() } M.No -> {} } }\n'
    made = 'val e = M.Db(shared Bx(D(%s, 1)))'
    same('payload_given', made % 'shared Cell(0)', 'hit(e)', 'hit(e)', enum + hit)
    ACCEPT['same.payload_bound'] = program(B + enum, made % 'shared Cell(0)', 'match e {', '    M.Db(b) -> {',
                                           beside('b.put()', 'b.put()'), '    }', '    M.No -> {}', '}')
    same('weak_argument', OWN, 'b.put()', 'go(b.weak())', 'func go(w: weak Bx) {\n    val x = w.shared()\n    if x != null { x.put() }\n}\n')
    two = 'val e = M.Db(shared Bx(D(c, 1)))\nval f = M.Db(shared Bx(D(c, 1)))'
    apart('payloads', two, 'hit(e)', 'hit(f)', enum + hit)
    apart('tuple_names', 'val (a, b) = (shared Bx(D(c, 1)), shared Bx(D(c, 1)))', 'a.put()', 'b.put()')
    apart('tuple_given', 'val p = (shared Bx(D(c, 1)), shared Bx(D(c, 1)))', 'one(p)', 'two(p)',
          'func one(p: (shared Bx, shared Bx)) {\n    val (x, y) = p\n    x.put()\n}\nfunc two(p: (shared Bx, shared Bx)) {\n    val (x, y) = p\n    y.put()\n}\n')
    vs = 'object V {\n    val m: shared Mutex[D]\n    readonly func put() { for i in range(1000) { self.m.lock().get().c.v += 1 } }\n}\n'
    UNMARKED['turn_global_elements'] = program(
        CELL + vs + 'val G = [V(shared Mutex(D(shared Cell(0), 1))), V(shared Mutex(D(shared Cell(0), 1)))]\nfunc go(i: Int) { G[i].put() }\n',
        'for i in range(2) parallel { go(i) }')


def neighbours():
    ACCEPT['ended'] = program(B, MADE, READS, 'println("{await t}")\nb.put()')
    ACCEPT['new_object'] = program(B, OWN, READS, 'b.put()\nprintln("{await t}")')
    count = 'object Ct {\n    val m: Mutex[%s]\n    init() { self.m = Mutex(%s) }\n    readonly func up() {\n        val g = self.m.lock()\n        %s\n    }\n}\n'
    ACCEPT['numbers'] = program(CELL + count % ('Int', '0', 'g.set(g.get() + 1)'), 'val b = shared Ct()', READS, 'b.up()\nprintln("{await t}")')
    ACCEPT['other_type'] = program(CELL + 'object Ot {\n    var v: Int\n    init() { self.v = 0 }\n}\n' + count % ('shared Ot', 'shared Ot()', 'g.get().v += 1'),
                                   'val b = shared Ct()', READS, 'b.up()\nprintln("{await t}")')
    # A write under a lock of its own, through what a read guard hands out.
    ACCEPT['read_guard'] = program(B + APP + 'func go(a: App) { a.b.put() }\n', 'val l = RWLock(App(shared Bx(D(shared Cell(0), 1))))\ngo(l.read().get())')
    REJECT['read_guard'] = program(B + 'object App {\n    val b: shared Bx\n    val c: shared Cell\n}\nfunc go(a: App) { a.b.put() }\nfunc see(a: App) { println("{rd(a.c)}") }\n',
                                   'val l = shared RWLock(App(shared Bx(D(c, 1)), c))', beside('go(l.read().get())', 'see(l.read().get())'))
    # A tree is walked once.
    tree = ('enum Tree { Leaf(Int), Fork(Tree, Tree) }\nenum Twig[T] { Tip(T), Split(Twig[T], Twig[T]) }\n'
            'func size(t: Tree, u: Twig[Int]) -> Int { return 1 }\n')
    ACCEPT['tree'] = program(CELL + tree, READS, 'println("{size(Tree.Fork(Tree.Leaf(1), Tree.Leaf(2)), Twig.Tip(1))}")\nprintln("{await t}")')

    turns = 'for i in range(4) parallel { if i %% 2 == 0 { b1.put() } else { %s } }'
    EVERY['turn_outside'] = program(B, TWO, turns % 'println("{rd(c)}")')
    UNMARKED['turn_two_locks'] = program(B, TWO, turns % 'b2.put()')
    UNMARKED['turn_elements'] = program(B, 'val bs = [shared Bx(D(shared Cell(0), 1)), shared Bx(D(shared Cell(0), 1))]',
                                        'for i in range(2) parallel { bs[i].put() }')

    # The lock has no name that both sides show, and each object is in one lock.
    both = 'val b1 = shared Bx(D(shared Cell(0), 1))\nval b2 = shared Bx(D(shared Cell(0), 1))\nval bs = [b1, b2]'
    same('list_elements', both + '\nval x = bs[0]\nval y = bs[1]', 'x.put()', 'y.put()')
    ACCEPT['same.list_loop'] = program(B, both, 'for b in bs { spawn("t") { b.put() } }')
    same('field_by_init', OWN + '\nval a = App(b)', 'a.b.put()', 'b.put()', KEEP)
    ACCEPT['same.sent'] = program(B + CHANNEL, OWN, beside(TAKE, 'ch.send(b)\nb.put()'))


def turns():
    """The lock is named by a binding of a loop's turn (#3703): on the next turn
    the name is another lock, and the task of the turn before may still run."""
    put = 'for k in range(3000) { m.lock().get().v += 1 }'
    get = 'spawn("t") {\n        var s = 0\n        for k in range(30000) { s += m.lock().get().v }\n        println("{s >= 0}")\n        return 1\n    }'
    ms = 'val ms = [shared Mutex(c), shared Mutex(c)]'
    bs = 'val bs = [shared Bx(D(c, 1)), shared Bx(D(c, 1))]'
    see = 'spawn("t") {\n        for k in range(3000) { println("{b.get() >= 0}") }\n        return 1\n    }'

    def loop(*body, head='for i in range(2)'):
        return head + ' {\n    ' + '\n    '.join(body) + '\n}'

    def later(name, *parts, decls='', base=CELL):
        REJECT['turn.' + name] = program(base + decls, *parts)

    def alone(name, *parts, decls='', base=CELL, into=None):
        (ACCEPT if into is None else into)['turn.' + name] = program(base + decls, *parts)
    own = 'val m = ms[i]'
    later('val', ms, loop(own, put, get))
    later('after_the_task', ms, loop(own, get, put))
    later('object', bs, loop('val b = bs[i]', 'b.put()', see), base=B)
    later('given', bs, loop('val b = bs[i]', 'go(b)', see), base=B, decls='func go(b: shared Bx) { b.put() }\n')
    later('each', ms, loop(put, get, head='for m in ms'))
    later('while', ms, 'var i = 0', loop('i += 1', 'val m = ms[i - 1]', put, get, head='while i < 2'))
    later('tuple', ms, loop('val (m, n) = (ms[i], i)', put, get, 'println("{n}")'))
    later('payload', 'val es = [E.Some(shared Mutex(c)), E.Some(shared Mutex(c))]',
          loop('match es[i] {', '    E.Some(m) -> {', put, get, '    }', '    E.None -> {}', '}'),
          decls='enum E { Some(shared Mutex[shared Cell]), None }\n')
    later('optional', 'val ms: [shared Mutex[shared Cell]?] = [shared Mutex(c), shared Mutex(c)]',
          loop('val m = ms[i]', 'if m != null {', put, get, '}'))
    later('copied', ms, loop('val x = ms[i]', 'val m = x', put, get))
    later('new_lock', loop('val m = shared Mutex(c)', put, get))
    later('lambda', ms, 'val f = func(m: shared Mutex[shared Cell]) {\n    ' + put + '\n    ' + get + '\n}\nf(ms[0])\nf(ms[1])')
    later('lambda_loop', 'val f = func(ms: [shared Mutex[shared Cell]]) {\n' + loop(own, put, get) + '\n}', 'f([shared Mutex(c), shared Mutex(c)])')
    later('nested', ms, loop('for k in range(1) {', own, put, get, '}'))
    later('handle_moved', ms, 'var ts: [Task[Int]] = []', loop(own, put, 'val t = ' + get, 'ts.push(t.take())'))
    later('no_handle', ms, loop(own, put, 'val _ = ' + get))
    later('other_task', ms, loop(own, 'spawn("w") {', put, '}', get))
    later('in_a_task', ms, 'val o = spawn("o") {', loop(own, put, get), 'return 1', '}', 'println("{await o}")')
    later('called', ms, loop(own, 'val f = func() {', put, '}', 'f()', get))
    later('left_by_a_call', ms, loop(own, put, 'go(m)'),
          decls='func go(m: shared Mutex[shared Cell]) {\n    ' + get + '\n}\n')
    later('returned_by_a_call', ms, 'var ts: [Task[Int]] = []', loop(own, put, 'val t = go(m)', 'ts.push(t.take())'),
          decls='func go(m: shared Mutex[shared Cell]) -> Task[Int] {\n    val t = ' + get + '\n    return t.take()\n}\n')
    later('rwlock', 'val ms = [shared RWLock(c), shared RWLock(c)]',
          loop(own, put.replace('lock()', 'write()'), get.replace('lock()', 'read()')))
    later('set_later', loop('val m: shared Mutex[shared Cell?] = shared Mutex(null)', 'm.lock().set(c)', get2 := get.replace(
        's += m.lock().get().v', 'val g = m.lock()\n            val x = g.get()\n            if x != null { s += x.v }'), get2.replace('s += x.v', 'x.v += 1')))
    later('interface', 'val bs = [sv(c), sv(c)]', loop('val b = bs[i]', 'b.put()', see), base=CELL + SV + BX_SV)

    # The task is over before its lock's name is another lock.
    end = 'println("{await t}")'
    alone('awaited', ms, loop(own, 'val t = ' + get, put, end))
    alone('awaited_first', ms, loop(own, put, 'val t = ' + get, end, put))
    alone('awaited_object', bs, loop('val b = bs[i]', 'b.put()', 'val t = ' + see, 'b.put()', end), base=B)
    alone('awaited_each', ms, loop(put, 'val t = ' + get, put, end, head='for m in ms'), into=OVER)
    alone('awaited_lambda', ms, 'val f = func(m: shared Mutex[shared Cell]) {\n    val t = ' + get + '\n    ' + put + '\n    ' + end + '\n}\nf(ms[0])\nf(ms[1])')
    alone('awaited_call', ms, loop(own, 'val t = go(m)', put, end),
          decls='func go(m: shared Mutex[shared Cell]) -> Task[Int] {\n    val t = ' + get + '\n    return t.take()\n}\n')
    alone('left_at_the_end', ms, loop(own, 'val t = ' + get, put, 'if i == 1 { break }', end))
    # (The end of its handle waits for a task, 7.1.)
    alone('one_awaited', ms, loop(own, put, 'val t = ' + get, 'if i == 1 { println("{await t}") }'))
    alone('continued', ms, loop(own, put, 'val t = ' + get, 'if i == 0 { continue }', end))
    alone('handle_ends', ms, loop(own, put, 'val t = ' + get))
    # One lock, declared outside the loop or a copy of that one.
    alone('one_lock', 'val m = shared Mutex(shared Cell(0))', loop(put, get))
    alone('one_lock_copied', 'val x = shared Mutex(shared Cell(0))', loop('val m = x', put, get))
    alone('one_field', OWN, loop('val m = b', 'm.put()', see), base=B)
    # Each turn has an object and a lock of its own.
    alone('own_object', loop('val m = shared Mutex(shared Cell(0))', put, get))
    alone('own_object_read', loop('val m = shared Mutex(shared Cell(0))', get, put))
    alone('own_boxed', loop('val b = shared Bx(D(shared Cell(0), 1))', 'b.put()', see), base=B)
    alone('own_guard', loop('val m = shared Mutex(shared Cell(0))', 'if true {', '    val g = m.lock()', '    g.get().v = 1', '}', get))
    # (The locks of all turns are kept, and each object still has the one.)
    alone('own_kept', 'var xs: [shared Mutex[shared Cell]] = []',
          loop('val m = shared Mutex(shared Cell(0))', 'xs.push(m)', put, get), 'for x in xs { println("{x.lock().get().v >= 0}") }')
    later('kept', 'var xs: [shared Mutex[shared Cell]] = []', loop('val m = shared Mutex(c)', 'xs.push(m)', put, get))
    alone('numbers', 'val ns = [shared Mutex(0), shared Mutex(0)]',
          loop('val m = ns[i]', 'm.lock().set(1)', 'spawn("t") { println("{m.lock().get()}") }'))


# An engine of two places, each a lock around a `Cell`. A call takes one of
# them, and nothing says which.
EN = '''object En {
    val a: Mutex[shared Cell]
    val b: Mutex[shared Cell]
    readonly func hit(k: Int) {
        for i in range(10000) {
            if k == 0 { self.a.lock().get().v += 1 } else { self.b.lock().get().v += 1 }
        }
    }
}
func mk() -> shared Cell { return shared Cell(0) }
'''
# (A program with a method that puts what it is given in a lock shows nothing.)
ENP = EN.replace('}\nfunc mk', '''    readonly func put(k: Int, c: shared Cell) { if k == 0 { self.a.lock().set(c) } else { self.b.lock().set(c) } }
}
func mk''')
ENI = EN.replace('    readonly func hit', '    init(x: shared Cell, y: shared Cell) {\n        self.a = Mutex(x)\n        self.b = Mutex(y)\n    }\n    readonly func hit')
SL = '''object Sl {
    val m: Mutex[shared Cell]
    readonly func hit() { for i in range(10000) { self.m.lock().get().v += 1 } }
}
func mk() -> shared Cell { return shared Cell(0) }
'''


def many_locks():
    """Many locks around objects of one type. When no object is in two locks,
    nor named outside one, whatever two calls meet at is ordered by the lock
    it is in, and it need not have a name."""
    hits = 'e.hit(0)', 'e.hit(1)'

    def one(name, setup, decls='', base=EN, sides=hits):
        ACCEPT['many.' + name] = program(CELL + base + decls, 'c.v = 1', setup, beside(*sides))

    def two(name, setup, decls='', base=EN, sides=hits):
        REJECT['many.' + name] = program(CELL + base + decls, setup, beside(*sides))
    new, sl = 'val e = shared En(Mutex(shared Cell(0)), Mutex(shared Cell(0)))', ('hit(e[0])', 'hit(e[1])')
    slots = 'func hit(s: shared Sl) { s.hit() }\n'
    one('new', new)
    one('factory', 'val e = shared En(Mutex(mk()), Mutex(mk()))')
    one('local', 'val x = shared Cell(0)\nval y = mk()\nval e = shared En(Mutex(x), Mutex(y))')
    one('init', 'val x = shared Cell(0)\nval e = shared En(x, shared Cell(0))', base=ENI)
    one('init_of_init', 'val e = shared Eo(shared Cell(0))', 'object Eo {\n    val e: shared En\n    init(x: shared Cell) { self.e = shared En(x, mk()) }\n'
        '    readonly func hit(k: Int) { self.e.hit(k) }\n}\n', base=ENI)
    one('list', 'var e: [shared Sl] = []\nfor i in range(2) { e.push(shared Sl(Mutex(shared Cell(0)))) }\nval x = e[0]\nval y = e[1]',
        base=SL, sides=('x.hit()', 'y.hit()'))
    one('named_in_the_loop', 'var e: [shared Sl] = []\nfor i in range(2) {\n    val n = mk()\n    e.push(shared Sl(Mutex(n)))\n}\nval x = e[0]\nval y = e[1]',
        base=SL, sides=('x.hit()', 'y.hit()'))
    one('global_table', 'val z = 0', 'val gt = [1, 2, 3]\nfunc mt() -> shared Cell { return shared Cell(gt[1]) }\nval e = shared En(Mutex(mt()), Mutex(mt()))\n')
    ACCEPT['many.again'] = program(CELL + EN, new, 'c.v = 1\nvar ts: [Task[Int]] = []\nfor i in range(3) {\n    var t = spawn("t") {\n        e.hit(i % 2)\n        return 1\n    }\n'
                                   '    ts.push(t.take())\n}\nfor t in ts { await t }')
    ACCEPT['many.turns'] = program(CELL + EN, new, 'c.v = 1\nfor i in range(4) parallel { e.hit(i % 2) }')
    fill = '''    readonly func fill(k: Int) {
        if k == 0 { go(self.a) } else { go(self.b) }
    }
}
func go(m: Mutex[shared Cell]) {
    val g = m.lock()
    %s
}
func mk()'''
    filled = lambda body: EN.replace('}\nfunc mk()', fill % body.replace('\n', '\n    '))
    fills = 'e.fill(0)\n        e.hit(0)', 'e.fill(1)\ne.hit(1)\ne.fill(0)'
    one('set_new', new, base=filled('g.set(mk())'), sides=fills)
    one('set_and_used', new, base=filled('val n = mk()\ng.set(n)\nn.v += 1'), sides=fills)
    one('read_write', 'val e = shared Er(RWLock(mk()), RWLock(mk()))', '''object Er {
    val a: RWLock[shared Cell]
    val b: RWLock[shared Cell]
    readonly func hit(k: Int) {
        for i in range(3000) {
            if k == 0 { self.a.write().get().v += 1 } else { if self.b.read().get().v < 0 { return } }
        }
    }
}
''')
    one('direct', 'val ks = [shared Mutex(mk()), shared Mutex(mk())]',
        sides=('for i in range(3000) { ks[0].lock().get().v += 1 }', 'for i in range(3000) { ks[i % 2].lock().get().v += 1 }'))
    one('object_in', 'val e = shared Em(Mutex(D(mk(), 1)), Mutex(D(mk(), 2)))', '''object Em {
    val a: Mutex[D]
    val b: Mutex[D]
    readonly func hit(k: Int) { for i in range(3000) { if k == 0 { self.a.lock().get().c.v += 1 } else { self.b.lock().get().c.v += 1 } } }
}
''')

    # One object in two of the places, or in one and named beside it.
    into = 'val e = shared En(Mutex(%s), Mutex(%s))'
    two('one_object', into % ('c', 'c'), sides=('e.hit(0)\n        e.hit(1)', 'e.hit(1)\ne.hit(0)'))
    two('one_local', 'val x = c\nval y = c\n' + into % ('x', 'y'))
    two('one_tuple', 'val (x, y) = (c, c)\n' + into % ('x', 'y'))
    two('one_element', 'val xs = [c]\n' + into % ('xs[0]', 'xs[0]'))
    two('one_result', into % ('id(c)', 'id(c)'), 'func id(c: shared Cell) -> shared Cell { return c }\n')
    two('one_global', into % ('mg()', 'mg()'), 'val gc = shared Cell(0)\nfunc mg() -> shared Cell { return gc }\n')
    two('one_global_field', into % ('mg()', 'mg()'), 'val gd = D(shared Cell(0), 1)\nfunc mg() -> shared Cell {\n    val d = gd\n    return d.c\n}\n')
    two('one_factory', into % ('mg()', 'shared Cell(0)') + '\ne.put(1, gl.lock().get())', 'val gl = Mutex(shared Cell(0))\nfunc mg() -> shared Cell {\n    val n = shared Cell(0)\n    gl.lock().set(n)\n    return n\n}\n', base=ENP)
    two('one_optional', 'val o: shared Cell? = c\nif o == null { return }\n' + into % ('o', 'o'))
    two('one_weak', 'val w = c.weak()\nval x = w.shared()\nif x == null { return }\n' + into % ('x', 'c'))
    two('one_in_the_loop', 'var e: [shared Sl] = []\nfor i in range(2) { e.push(shared Sl(Mutex(c))) }\nval x = e[0]\nval y = e[1]', base=SL, sides=('x.hit()', 'y.hit()'))
    two('one_set', into % ('mk()', 'mk()') + '\ne.put(0, c)\ne.put(1, c)', base=ENP)
    two('one_init', 'val e = shared En(c, c)', base=ENI)
    two('one_init_calls', 'val e = [shared Sj(c), shared Sj(c)]\nval x = e[0]\nval y = e[1]', 'object Sj {\n    val s: Sl\n    init(c: shared Cell) { self.s = Sl(Mutex(c)) }\n    readonly func hit() { self.s.hit() }\n}\n',
        base=SL, sides=('x.hit()', 'y.hit()'))
    two('init_twice', 'val e = shared En(mk())', base=ENI.replace('y: shared Cell', '').replace('shared Cell, )', 'shared Cell)').replace('Mutex(y)', 'Mutex(x)'))
    two('init_local', 'val e = shared En(1)', base=ENI.replace('x: shared Cell, y: shared Cell', 'n: Int').replace('self.a = Mutex(x)', 'val x = shared Cell(n)\n        self.a = Mutex(x)').replace('Mutex(y)', 'Mutex(x)'))
    two('init_twice_owned', 'val e = En(mk())', base=ENI.replace('y: shared Cell', '').replace('shared Cell, )', 'shared Cell)').replace('Mutex(y)', 'Mutex(x)'))
    two('one_generic', 'val e = [shared Gx(c), shared Gx(c)]\nval x = e[0]\nval y = e[1]', 'object Gx[T] {\n    val m: Mutex[T]\n    init(v: T) { self.m = Mutex(v) }\n}\nfunc hit(g: shared Gx[shared Cell]) { for i in range(10000) { g.m.lock().get().v += 1 } }\n',
        sides=('hit(x)', 'hit(y)'))
    two('one_kept', 'val e = shared Ek(mk())', '''object Ek {
    val a: Mutex[shared Cell]
    val b: Mutex[shared Cell]
    init(x: shared Cell) {
        self.a = Mutex(shared Cell(0))
        self.b = Mutex(shared Cell(0))
        self.a.lock().set(x)
        self.b.lock().set(x)
    }
    readonly func hit(k: Int) { for i in range(10000) { if k == 0 { self.a.lock().get().v += 1 } else { self.b.lock().get().v += 1 } } }
}
''')
    two('object_shared', 'val d = D(c, 1)\nval e = shared Em(Mutex(d), Mutex(D(c, 2)))', '''object Em {
    val a: Mutex[D]
    val b: Mutex[D]
    readonly func hit(k: Int) { for i in range(10000) { if k == 0 { self.a.lock().get().c.v += 1 } else { self.b.lock().get().c.v += 1 } } }
}
''')
    two('named_outside', into % ('c', 'mk()'), sides=('rd(c)', 'e.hit(0)'))
    two('set_named_before', new, base=filled('g.set(mk())').replace('    val g = m.lock()\n    g.set(mk())', '    val n = mk()\n    for i in range(1) {\n        val g = m.lock()\n        g.set(n)\n    }\n    val own = Mutex(0)\n    for i in range(20000) {\n        own.lock().set(i)\n        n.v += 1\n    }'),
        sides=('e.fill(0)', 'for i in range(20) { e.hit(0) }'))
    two('set_in_two', new, base=EN.replace('}\nfunc mk()', '''    readonly func both() {
        val g = self.a.lock()
        val h = self.b.lock()
        val n = mk()
        g.set(n)
        h.set(n)
    }
}
func mk()''') , sides=('e.both()\n        e.hit(0)', 'for i in range(20) { e.hit(1) }'))
    two('interface', 'val x: Sh = Cs(0)\nval o = shared x.take()\nval e = shared Ef(Mutex(o), Mutex(o))', '''interface Sh { func up() }
object Ef {
    val a: Mutex[shared Sh]
    val b: Mutex[shared Sh]
    readonly func hit(k: Int) { for i in range(10000) { if k == 0 { self.a.lock().get().up() } else { self.b.lock().get().up() } } }
}
object Cs impl Sh {
    var v: Int
    init(v: Int) { self.v = v }
    func up() { self.v += 1 }
}
''')

    # Named after it is put there: the lock keeps no use of that name out.
    REJECT['many.set_named_after'] = program(CELL + '''func mk() -> shared Cell { return shared Cell(0) }
func bump(c: shared Cell) {
    val own = Mutex(0)
    for i in range(2000) {
        own.lock().set(i)
        c.v += 1
    }
}
func go(m: shared Mutex[shared Cell]) {
    val n = mk()
    m.lock().set(n)
    bump(n)
}
''', 'c.v = 1\nval m = shared Mutex(mk())', beside('for i in range(300) { go(m) }', 'for i in range(100000) { m.lock().get().v += 1 }'))

    # A lock made with its type written out is a lock like any other.
    typed = into.replace('Mutex(', 'Mutex[shared Cell](')
    both = 'e.hit(0)\n        e.hit(1)', 'e.hit(1)\ne.hit(0)'
    one('typed_new', typed % ('mk()', 'mk()'))
    two('typed', typed % ('c', 'c'), sides=both)
    two('typed_optional', into.replace('Mutex(', 'Mutex[shared Cell?](') % ('c', 'c'), sides=both,
        base=EN.replace('Mutex[shared Cell]', 'Mutex[shared Cell?]').replace('self.a.lock().get().v += 1', '{ val x = self.a.lock()\n val y = x.get()\n if y != null { y.v += 1 } }').replace(
            'self.b.lock().get().v += 1', '{ val x = self.b.lock()\n val y = x.get()\n if y != null { y.v += 1 } }'))
    two('typed_rwlock', 'val e = shared Er(RWLock[shared Cell](c), RWLock[shared Cell](c))', '''object Er {
    val a: RWLock[shared Cell]
    val b: RWLock[shared Cell]
    readonly func hit(k: Int) { for i in range(10000) { if k == 0 { self.a.write().get().v += 1 } else { self.b.write().get().v += 1 } } }
}
''', sides=both)
    two('typed_init', 'val e = shared En(mk())', base=ENI.replace('y: shared Cell', '').replace('shared Cell, )', 'shared Cell)').replace('Mutex(y)', 'Mutex[shared Cell](x)').replace('Mutex(x)', 'Mutex[shared Cell](x)'), sides=both)
    two('typed_global', 'val d = gc', 'val gc = shared Cell(0)\nval ga = Mutex[shared Cell](gc)\nval gb = Mutex[shared Cell](gc)\n'
        'func hit(k: Int) { for i in range(10000) { if k == 0 { ga.lock().get().v += 1 } else { gb.lock().get().v += 1 } } }\n', sides=('hit(0)', 'hit(1)'))

    # A lock that holds an interface value: a method may take a handle out of it,
    # or put one in, so its object may be in two locks however it was stored.
    ish = '''interface Sh {
    func up()
    func link(c: shared Cell)
    readonly func cell() -> shared Cell
}
object Cs impl Sh {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
    func up() { self.c.v += 1 }
    func link(c: shared Cell) { self.c = c }
    readonly func cell() -> shared Cell { return self.c }
}
func ms() -> shared Sh {
    val x: Sh = Cs(shared Cell(0))
    return shared x.take()
}
func link(s: shared Sh, c: shared Cell) { s.link(c) }
object Ei {
    val a: Mutex[shared Sh]
    val b: Mutex[shared Sh]
    readonly func hit(k: Int) { for i in range(10000) { if k == 0 { self.a.lock().get().up() } else { self.b.lock().get().up() } } }
}
object Bs {
    var s: Sh
    init() { self.s = Cs(shared Cell(0)) }
}
func hit(m: shared Mutex[shared Sh]) { for i in range(10000) { m.lock().get().up() } }
func hbs(m: shared Mutex[shared Bs]) { for i in range(10000) { m.lock().get().s.up() } }
'''
    ei, both = 'val e = shared Ei(Mutex(ms()), Mutex(ms()))', ('for i in range(5) { e.hit(0) }', 'for i in range(5) { e.hit(1) }')
    two('interface_linked', ei + '\ne.a.lock().get().link(c)\ne.b.lock().get().link(c)', ish, sides=both)
    two('interface_linked_by_function', ei + '\nlink(e.a.lock().get(), c)\nlink(e.b.lock().get(), c)', ish, sides=both)
    two('interface_linked_in_two_locks', 'val x = shared Mutex(ms())\nval y = shared Mutex(ms())\nx.lock().get().link(c)\ny.lock().get().link(c)', ish, sides=('hit(x)', 'hit(y)'))
    two('interface_field_assigned', 'val x = shared Mutex(shared Bs())\nval y = shared Mutex(shared Bs())\nx.lock().get().s = Cs(c)\ny.lock().get().s = Cs(c)', ish, sides=('hbs(x)', 'hbs(y)'))
    OVER['many.interface_in_two_locks'] = program(CELL + ish, 'c.v = 1\nval x = shared Mutex(ms())\nval y = shared Mutex(ms())', beside('hit(x)', 'hit(y)'))
    kept = ish + 'func use(m: shared Mutex[shared Sh]) {\n    %s\n}\n'
    pair = 'for i in range(5) { use(k) }', 'for i in range(5) { use(k) }'
    for name, body in (('kept', 'val s = m.lock().get()\n    for i in range(10000) { s.up() }'),
                       ('gives_out', 'val c = m.lock().get().cell()\n    val own = Mutex(0)\n    for i in range(10000) {\n        own.lock().set(i)\n        c.v += 1\n    }')):
        GAPS['many.interface_' + name] = (3871, program(CELL + kept % body, 'c.v = 1\nval k = shared Mutex(ms())', beside(*pair)))
    GAPS['many.interface_linked_where_made'] = (3871, program(
        CELL + ish + 'func make() -> shared Ei {\n    val x = shared Cell(0)\n    val e = shared Ei(Mutex(ms()), Mutex(ms()))\n    e.a.lock().get().link(x)\n    e.b.lock().get().link(x)\n    return e\n}\n',
        'c.v = 1\nval e = make()', beside(*both)))

    # What a private value is made of is asked of the code that makes it: a
    # lock that other code makes changes nothing.
    made = EN.replace('    readonly func hit', '''    init() {
        self.a = Mutex(mk())
        self.b = Mutex(mk())
    }
    readonly func hit''', 1)
    lone = 'func lone(q: shared Cell) -> Int {\n    val m = Mutex(q)\n    return m.lock().get().v\n}\n'
    one('made', 'val e = shared En()', base=made)
    one('made_beside_a_function', 'val e = shared En()', lone, base=made)
    one('made_beside_a_call', 'val e = shared En()\nif lone(c) < 0 { return }', lone, base=made)
    one('made_beside_a_lock', 'val e = shared En()\nval m = Mutex(c)\nif m.lock().get().v + c.v < 0 { return }', base=made)
    # (`map` with a lambda written there runs what is read with it; `m.set(c)` in
    # the function that holds the value may be on any lock.)
    one('made_beside_a_map', 'val e = shared En()\nif lone(c) < 0 { return }', lone, base=made.replace('init() {', 'init() {\n        val n = 1\n        val qs = [1, 2].map(func(x: Int) -> Int { return x + n })'))
    OVER['many.made_beside_a_set'] = program(CELL + made, 'val e = shared En()\nval m = Mutex(mk())\nm.lock().set(c)\nc.v = 1', beside('e.hit(0)', 'e.hit(1)'))
    one('used_before', 'val e = shared En()', base=made.replace('self.a = Mutex(mk())', 'val x = mk()\n        x.v = 5\n        for i in range(3) { x.v += i }\n        self.a = Mutex(x)'))
    two('used_before_and_twice', 'val e = shared En()', base=made.replace('self.a = Mutex(mk())', 'val x = mk()\n        x.v = 5\n        self.a = Mutex(x)').replace('Mutex(mk())', 'Mutex(x)'), sides=both)
    two('refilled', 'val e = shared En()\ne.refill()', base=made.replace('    readonly func hit', '''    readonly func refill() {
        val x = mk()
        self.a.lock().set(x)
        self.b.lock().set(x)
    }
    readonly func hit''', 1), sides=both)
    two('refilled_by_a_function', 'val e = shared En()\nrefill(e)', 'func refill(e: shared En) {\n    val x = mk()\n    e.a.lock().set(x)\n    e.b.lock().set(x)\n}\n', base=made, sides=both)
    two('refilled_here', 'val e = shared En()\nval x = mk()\ne.a.lock().set(x)\ne.b.lock().set(x)', base=made, sides=both)
    two('assigned_here', 'val e = shared En()\nval x = mk()\ne.a = Mutex(x)\ne.b = Mutex(x)', base=made.replace('val a: Mutex', 'var a: Mutex').replace('val b: Mutex', 'var b: Mutex'), sides=both)
    one('lock_in_a_lock', 'val e = shared Eb()', '''object Bi {
    val m: Mutex[shared Cell]
    init() { self.m = Mutex(mk()) }
    readonly func put() { self.m.lock().get().v += 1 }
}
object Eb {
    val a: Mutex[shared Bi]
    init() { self.a = Mutex(shared Bi()) }
    readonly func hit() { for i in range(3000) { self.a.lock().get().put() } }
}
''', sides=('e.hit()', 'e.hit()'))

    # An interface method called on what a read guard hands out.
    see = '''interface Sh {
    func up()
    readonly func see() -> Int
}
object Cs impl Sh {
    var v: Int
    init(v: Int) { self.v = v }
    func up() { self.v += 1 }
    readonly func see() -> Int { return self.v }
}
func ms() -> shared Sh {
    val x: Sh = Cs(0)
    return shared x.take()
}
func up(x: shared Sh) { x.up() }
func see(x: shared Sh) -> Int { return x.see() }
func hit(k: shared RWLock[shared Sh]) { for i in range(20000) { %s } }
'''
    held = 'val k = shared RWLock(ms())'
    bound = 'val g = k.read()\n val x = g.get()\n '
    for name, use in (('direct', 'k.read().get().up()'), ('bound', bound + 'x.up()'), ('given', 'up(k.read().get())'), ('bound_given', bound + 'up(x)')):
        two('read_guard_' + name, held, see % use, sides=('hit(k)', 'hit(k)'))
    for name, use in (('see', 'if k.read().get().see() < 0 { return }'), ('bound_see', bound + 'if x.see() < 0 { return }'), ('given_see', 'if see(k.read().get()) < 0 { return }'),
                      ('write', 'k.write().get().up()'), ('bound_write', bound.replace('read', 'write') + 'x.up()')):
        one('read_guard_' + name, held, see % use, sides=('hit(k)', 'hit(k)'))

    # A callee that only puts another value in the lock uses no object in it.
    keep = 'val keep = [shared Mutex([shared Cell(0)]), shared Mutex([shared Cell(0)])]\nval named = [shared Cell(1), shared Cell(2)]\n'
    clear = keep + 'func clear(i: Int) {\n    val g = keep[i].lock()\n    g.set([])\n}\n'
    fillk = 'for i in range(2) { keep[i].lock().set([named[i]]) }'
    two('replaced_and_named_after', 'val z = 0', '''val slots = [shared Mutex(shared Cell(0)), shared Mutex(shared Cell(0))]
func go(i: Int) {
    val n = shared Cell(0)
    slots[i].lock().set(n)
    val own = Mutex(0)
    for i in range(2000) {
        own.lock().set(i)
        n.v += 1
    }
}
func hit(i: Int) { for x in range(10000) { slots[i].lock().get().v += 1 } }
''', sides=('for i in range(20) { go(0) }', 'for i in range(20) { hit(0) }'))
    one('replaced', fillk, clear, sides=('clear(0)', 'clear(1)'))
    one('replaced_argument', 'val k = shared Mutex([c])', 'func clear(k: shared Mutex[[shared Cell]]) { k.lock().set([]) }\n', sides=('clear(k)', 'println("{c.v}")'))
    two('replaced_and_read', fillk.replace('named[i]', 'named[0]'), clear.replace('    g.set([])', '    for x in range(10000) {\n        val l = g.get()\n        val o = l[0]\n        o.v += 1\n    }'), sides=('clear(0)', 'clear(1)'))
    two('replaced_by_helper', fillk.replace('named[i]', 'named[0]'), clear.replace('    g.set([])', '    up(g)\n    g.set([])') + 'func up(g: MutexGuard[[shared Cell]]) { for x in range(20000) {\n        val l = g.get()\n        val o = l[0]\n        o.v += 1\n    } }\n', sides=('clear(0)', 'clear(1)'))
    two('replaced_by_value', fillk.replace('named[i]', 'named[0]'), clear.replace('clear(i: Int)', 'clear(i: Int, f: func(MutexGuard[[shared Cell]]) -> Void)').replace('    g.set([])', '    f(g)\n    g.set([])')
        + 'func up(g: MutexGuard[[shared Cell]]) { for x in range(20000) {\n        val l = g.get()\n        val o = l[0]\n        o.v += 1\n    } }\n', sides=('clear(0, up)', 'clear(1, up)'))
    dr = '''object Dr {
    val c: shared Cell
    drop { for i in range(20000) { self.c.v += 1 } }
}
'''
    two('replaced_runs_a_block', 'val ks = shared Mutex([Dr(c)])\nval kt = shared Mutex([Dr(c)])', dr + 'func clear(k: shared Mutex[[Dr]]) { k.lock().set([]) }\n', sides=('clear(ks)', 'clear(kt)'))
    one('replaced_plain_block', 'val ks = shared Mutex([shared Dn(1)])\nval kt = shared Mutex([shared Dn(2)])', 'object Dn {\n    var n: Int\n    init(n: Int) { self.n = n }\n    drop { println("{self.n > 0}") }\n}\n'
        'func clear(k: shared Mutex[[shared Dn]]) { k.lock().set([]) }\n', sides=('clear(ks)', 'clear(kt)'))


def interfaces():
    """The lock is inside an interface value (#3702)."""
    alone = CELL + SV.split('func sv')[0] + BS
    base, sv, held = CELL + SV + BX_SV, 'val b = sv(c)', 'val b: Sv = Bx(D(c, 1))'
    cop, own, two = 'val b: Sv = Bs(shared Mutex(D(shared Cell(0), 1)))', held.replace('D(c', 'D(shared Cell(0)'), '\n'.join(held.replace('val b', 'val b' + i) for i in '12')

    def over(name, setup, main, decls=''):
        reader('interface.' + name, setup, main, decls, base)
    over('handle', sv, 'b.put()')
    over('argument', sv, 'go(b)', 'func go(b: shared Sv) { b.put() }\n')
    over('local', held, 'b.put()')
    over('lent', held, 'go(b)', 'func go(b: Sv) { b.put() }\n')
    over('field', 'val a = App(sv(c))', 'a.b.put()', 'object App { val b: shared Sv }\n')
    over('field_handle', 'val a = shared App(sv(c))', 'go(a)', 'object App { val b: shared Sv }\nfunc go(a: shared App) { a.b.put() }\n')
    over('field_owned', 'val a = shared App(Bx(D(c, 1)))', 'a.b.put()', 'object App { val b: Sv }\n')
    over('list', 'val bs = [sv(c)]', 'bs[0].put()')
    over('loop', 'val bs = [sv(c)]', 'for b in bs { b.put() }')
    over('map', 'var bs = Map[Int, shared Sv]()\nbs.put(1, sv(c))', 'val z = bs.get(1)\nif z != null { z.put() }')
    over('optional', 'val b: shared Sv? = sv(c)', 'if b != null { b.put() }')
    over('weak', sv + '\nval w = b.weak()', 'val u = w.shared()\nif u != null { u.put() }')
    over('payload', 'val e = E.Some(sv(c))', 'go(e)', 'enum E { Some(shared Sv), None }\nfunc go(e: E) { match e { E.Some(b) -> { b.put() } E.None -> {} } }\n')
    over('generic', 'val w = Wr[shared Sv](sv(c))', 'w.x.put()', 'object Wr[T] { val x: T }\n')
    over('closure', sv + '\nval f = func() { b.put() }', 'f()')
    over('defaulted', sv, 'b.twice()')
    over('in_a_lock', 'val m = shared Mutex(sv(c))', 'go(m)', 'func go(m: shared Mutex[shared Sv]) {\n    val x = m.lock().get()\n    x.put()\n}\n')
    over('two_implementors', 'val x: Sv = Nop(1)\nval bs = [shared x.take(), sv(c)]', 'bs[1].put()', NOP)
    over('wrapped', 'val b: Out = Log(Bx(D(c, 1)))', 'b.put()', LOG)
    over('handle_inside', 'val b: Sv = Far(shared Bx(D(c, 1)))', 'b.put()', FAR)
    over('global_var', 'gb = sv(c)', 'go()', 'var gb: shared Sv? = null\nfunc go() {\n    val x = gb\n    if x != null { x.put() }\n}\n')
    over('global_mutex', 'gm.lock().set(sv(c))', 'go()',
         'val gm: Mutex[shared Sv?] = Mutex(null)\nfunc go() {\n    val x = gm.lock().get()\n    if x != null { x.put() }\n}\n')
    for name, use in (('global_val', 'go()'), ('global_val_direct', 'gs.put()'), ('global_val_given', 'run(go)'),
                      ('global_val_lambda', 'run(func() { go() })')):
        REJECT['reader.interface.' + name] = program(
            base + 'val gc = shared Cell(0)\nval gs = sv(gc)\nfunc go() { gs.put() }\nfunc run(f: func() -> Void) { f() }\n', 'val d = gc',
            'val t = spawn("t") { return rd(d) }', use, 'println("{await t}")')
    REJECT['reader.function.global'] = program(
        B + 'val gc = shared Cell(0)\nval gb = shared Bx(D(gc, 1))\nval gf: threadsafe func() -> Void = func() { gb.put() }\nfunc go() { gf() }\n',
        'val d = gc', 'val t = spawn("t") { return rd(d) }', 'go()', 'println("{await t}")')
    writer('interface', held, 'b.put()', base=base)
    REJECT['writer.interface.sent'] = program(base + 'val ch = Channel[shared Sv](1)\n', sv, beside(TAKE, 'ch.send(b)\nprintln("{rd(c)}")'))
    apart('interface.two', two, 'b1.put()', 'b2.put()', base=base)
    apart('interface.fields', 'val a = App(Bx(D(c, 1)), Bx(D(c, 1)))', 'a.b.put()', 'a.e.put()', 'object App {\n    val b: Sv\n    val e: Sv\n}\n', base)
    apart('interface.outside_lock', LOCK + '\n' + held, 'for i in range(3000) { m.lock().get().c.v += 1 }', 'b.put()', base=base)
    # An implementor that takes one lock here and another there.
    apart('interface.two_locks', 'val b: Tw = Bz(D(c, 1), D(c, 2))', 'b.one()', 'b.other()', base=CELL + TW)
    apart('interface.var_lock', 'val b: Tw = Bv(shared Mutex(D(c, 1)), shared Mutex(D(c, 2)))', 'b.one()', 'b.other()',
          base=CELL + TW.split('object')[0] + BV)
    apart('interface.lock_list', 'val b: Tw = Bl([shared Mutex(D(c, 1)), shared Mutex(D(c, 2))])', 'b.one()', 'b.other()',
          base=CELL + TW.split('object')[0] + BL)
    apart('interface.wrapped_twice', 'val b: Tw = Bw(Bx(D(c, 1)), Bx(D(c, 1)))', 'b.one()', 'b.other()',
          base=base + TW.split('object')[0] + BW)
    REJECT['apart.interface.elements'] = program(base, 'val bs: [Sv] = [Bx(D(c, 1)), Bx(D(c, 1))]', beside('bs[0].put()', 'bs[1].put()\nprintln("{await t}")', False))

    def one(name, setup, task, main, decls='', into=None, base=base):
        same('interface.' + name, setup, task, main, decls, base, into)
    one('handle', own, 'b.put()', 'b.put()\nprintln("{b.get()}")')
    one('named_before', held, 'b.put()', 'b.put()')
    one('argument', own, 'go(b)', 'go(b)\nb.put()', 'func go(b: Sv) { b.put() }\n')
    one('defaulted', own, 'b.twice()', 'b.put()\nb.twice()')
    one('closure', own, 'run(func() { b.put() })', 'run(func() { b.put() })\nb.put()', 'func run(f: func() -> Void) { f() }\n')
    one('field', 'val a = App(Bx(D(shared Cell(0), 1)))', 'a.b.put()', 'go(a)', 'object App { val b: Sv }\nfunc go(a: App) { a.b.put() }\n')
    one('wrapped', 'val b: Out = Log(Bx(D(shared Cell(0), 1)))', 'b.put()', 'b.put()', LOG)
    one('two_implementors', own, 'b.put()', 'b.put()', NOP + FAR + BS)
    one('global', 'gs.put()', 'gs.put()', 'gs.put()\ngo()', 'val gs: Sv = Bx(D(shared Cell(0), 1))\nfunc go() { gs.put() }\n')
    one('copied', cop + '\nval d = b.copy()', 'b.put()', 'b.put()', base=alone)
    one('copied_twice', cop + '\nval d = b.copy()', 'd.put()', 'b.put()', base=alone)
    one('two_of_their_own', own + '\n' + own.replace('val b', 'val d'), 'b.put()', 'd.put()')
    ACCEPT['same.interface.workers'] = program(base, own, *(f'val t{i} = spawn("w") {{ b.put() return 1 }}' for i in range(4)),
                                               'b.put()', 'println("{await t0} {await t1} {await t2} {await t3}")')
    ACCEPT['same.interface.turns'] = program(alone, cop, 'for i in range(8) parallel { b.put() }')
    ACCEPT['same.interface.parameter'] = (base + 'func f(b: Sv) {\n' + lines(beside('b.put()', 'b.put()')) + '}\n' + program('', own, 'f(b)'))
    ACCEPT['same.interface.object'] = program(base + 'object Srv {\n    val b: Sv\n    func run() {\n' +
                                              '    ' + lines(beside('self.b.put()', 'self.b.put()')).replace('\n', '\n    ').rstrip(' ') + '}\n}\n', 'var s = Srv(Bx(D(shared Cell(0), 1)))', 's.run()')
    ACCEPT['interface.ended'] = program(base, sv, READS, 'println("{await t}")\nb.put()')
    ACCEPT['interface.new_object'] = program(base, own, READS, 'b.put()\nprintln("{await t}")')
    ACCEPT['interface.numbers'] = program(CELL + 'threadsafe interface Up { readonly func up() }\nobject Ct impl Up {\n    val m: Mutex[Int]\n    init() { self.m = Mutex(0) }\n'
                                          '    readonly func up() {\n        val g = self.m.lock()\n        g.set(g.get() + 1)\n    }\n}\n',
                                          'val x: Up = Ct()\nval b = shared x.take()', READS, 'b.up()\nprintln("{await t}")')
    turns = 'for i in range(4) parallel { if i % 2 == 0 { b1.put() } else { b2.put() } }'
    UNMARKED['turn_interfaces'] = program(alone, '\n'.join(cop.replace('val b', 'val b' + i) for i in '12'), turns)
    UNMARKED['turn_interface_elements'] = program(alone, 'val bs: [Sv] = [Bs(shared Mutex(D(shared Cell(0), 1))), Bs(shared Mutex(D(shared Cell(0), 1)))]', 'for i in range(2) parallel { bs[i].put() }')
    ACCEPT['same.interface.sent'] = program(alone + 'val ch = Channel[Sv](1)\n', cop, beside(TAKE, 'ch.send(b.copy())\nb.put()'))


def functions():
    """The lock is inside what a function value captured (#3702)."""
    base = B + HOOK
    hook, tf = MADE + '\nval h = Hook(func() { b.put() })', 'func() { b.put() }'
    of = 'func of(b: shared Bx) -> threadsafe func() -> Void { return func() { b.put() } }\n'
    run = 'func run(f: threadsafe func() -> Void) { f() }\n'
    ownh = 'val h = Hook(of(shared Bx(D(shared Cell(0), 1))))'

    def over(name, setup, main, decls=''):
        reader('function.' + name, setup, main, decls, base)
    over('field', hook, 'h.f()')
    over('field_handle', MADE + '\nval h = shared Hook(func() { b.put() })', 'go(h)', 'func go(h: shared Hook) { h.f() }\n')
    over('typed', MADE + '\nval f: threadsafe func() -> Void = ' + tf, 'f()')
    over('result', 'val f = of(shared Bx(D(c, 1)))', 'f()', of)
    over('given', MADE + '\nval f = of(b)', 'run(f)', of + run)
    over('given_lambda', MADE, 'run(' + tf + ')', run)
    over('list', 'val fs = [of(shared Bx(D(c, 1)))]', 'for f in fs { f() }', of)
    over('captured_lock', LOCK + '\nval h = Hook(func() { for i in range(3000) { m.lock().get().c.v += 1 } })', 'h.f()')
    over('captured_function', hook + '\nval f = func() { h.f() }', 'f()')
    over('captured_object', LOCK + '\nval a = Ax(m)\nval h = Hook(func() { a.put() })', 'h.f()',
         'object Ax {\n    val m: shared Mutex[D]\n    readonly func put() { for i in range(3000) { self.m.lock().get().c.v += 1 } }\n}\n')
    over('with_unsafe_twin', hook + '\nval k = shared Cell(1)\nval u = func() { k.v += 1 }\nu()', 'h.f()')
    writer('function', hook, 'h.f()', base=base)
    pool = 'val jobs = Channel[threadsafe func() -> Void](4)\n'
    REJECT['writer.function.sent'] = program(base + of + pool, MADE, beside('val j = jobs.recv()\n        j()', 'jobs.send(of(b))\nprintln("{rd(c)}")'))
    apart('function.two', TWO + '\nval h = Hook(func() { b1.put() })\nval k = Hook(func() { b2.put() })', 'h.f()', 'k.f()', base=base)
    apart('function.two_results', TWO + '\nval f = of(b1)\nval g = of(b2)', 'f()', 'g()', of, base)
    apart('function.two_in_one', TWO + '\nval f = func(i: Int) { if i == 0 { b1.put() } else { b2.put() } }', 'f(0)', 'f(1)', base=base)
    apart('function.beside_handle', TWO + '\nval f = of(b1)', 'f()', 'b2.put()', of, base)
    apart('function.captured_var', TWO + '\nvar b = b1\nval f = func() { b.put() }\nb = b2', 'b1.put()', 'f()', base=base)

    def one(name, setup, task, main, decls='', into=None):
        same('function.' + name, setup, task, main, decls, base, into)
    one('field', OWN + '\nval h = Hook(func() { b.put() })', 'h.f()', 'h.f()\nb.put()')
    one('typed', OWN + '\nval f: threadsafe func() -> Void = ' + tf, 'f()', 'f()\nb.put()')
    one('result', ownh, 'h.f()', 'h.f()', of)
    one('given', ownh + '\nval f = of(shared Bx(D(shared Cell(0), 1)))', 'f()', 'f()\nrun(f)', of + run)
    one('two_closures', OWN + '\nval f = func() { b.put() }\nval g = func() { b.put() }', 'f()', 'g()')
    one('with_unsafe_twin', ownh + '\nval k = shared Cell(1)\nval u = func() { k.v += 1 }\nu()', 'h.f()', 'h.f()', of)
    ACCEPT['same.function.workers'] = program(base + of, ownh, 'for i in range(4) { spawn("w") { h.f() } }\nh.f()')
    ACCEPT['same.function.turns'] = program(base + of, ownh, 'for i in range(8) parallel { h.f() }')
    ACCEPT['function.pool_of_numbers'] = program(
        CELL + pool, 'val m = shared Mutex(0)',
        'val t = spawn("w") {\n    for i in range(2) {\n        val j = jobs.recv()\n        j()\n    }\n    return 1\n}',
        'val u = spawn("w") {\n    for i in range(2) {\n        val j = jobs.recv()\n        j()\n    }\n    return 1\n}',
        'for i in range(4) {\n    jobs.send(func() {\n        val g = m.lock()\n        g.set(g.get() + i)\n    })\n}', 'println("{await t} {await u} {m.lock().get()}")')
    one('result_and_handle', OWN + '\nval f = of(b)', 'f()', 'b.put()', of)
    ACCEPT['same.function.sent'] = program(base + of + pool, OWN, beside('val j = jobs.recv()\n        j()', 'jobs.send(of(b))\nb.put()'))
    one('copied', OWN + '\nval f = of(b)\nval g = f', 'f()', 'g()', of)
    one('copied_field', OWN + '\nval h = Hook(of(b))\nval f = h.f\nval k = h', 'f()', 'k.f()', of)
    one('made_into_field', OWN + '\nval f = of(b)\nval h = Hook(f)', 'f()', 'h.f()', of)
    apart('function.copied', TWO + '\nval f = of(b1)\nval g = f\nval h = of(b2)', 'g()', 'h()', of, base)
    # Another function of the type has two locks: only where the code does
    # not show which one a value is does that take its name away.
    twice = 'func many(a: shared Bx, b: shared Bx) -> threadsafe func() -> Void { return func() { a.put() b.put() } }\n'
    one('beside_one_of_two_locks', OWN + '\nval f = func() { b.put() }\nval g = many(b, b)\ng()', 'f()', 'f()\nb.put()', twice)
    one('hides_two_locks', TWO.replace('D(c, 1)', 'D(shared Cell(0), 1)') + '\nval g = many(b1, b2)', 'g()', 'g()', twice)
    apart('function.hides_two_locks', TWO + '\nval g = many(b1, b2)', 'g()', 'g()', twice, base)


def leaving():
    """Does a call of a function value leave a task running? Then `await`
    does not end what the task did (#3702)."""
    take = 'func(shared Cell) -> Void'
    left = 'spawn("x") { for i in range(30000) { c.v += 1 } }'
    run = f'func run(f: {take}, c: shared Cell) {{ f(c) }}\n'
    lk = f'func lk(c: shared Cell) {{ {left} }}\n'
    quiet = 'func once(c: shared Cell) { for i in range(3000) { c.v += 1 } }\n'
    ends = 'await t\nprintln("{rd(c)}")'

    def row(name, decls, call, more='', setup=''):
        t = 'val t = spawn("t") {\n    ' + call + '\n    return 1\n}'
        REJECT['leaving.' + name] = program(CELL + run + lk + more + decls, setup, t, ends)
        ACCEPT['ended.' + name] = program(CELL + run + quiet.replace('once', 'lk') + more.replace(left, 'c.v += 1') +
                                          decls.replace(left, 'c.v += 1'), setup, t, ends)
    row('function', '', 'run(lk, c)')
    row('lambda', '', 'run(func(c: shared Cell) { lk(c) }, c)')
    row('lambda_itself', 'func go(c: shared Cell) { run(func(c: shared Cell) { ' + left + ' }, c) }\n', 'go(c)')
    row('method', 'object Wk {\n    val n: Int\n    readonly func go(c: shared Cell) { ' + left + ' }\n}\n',
        'run(func(c: shared Cell) { Wk(1).go(c) }, c)')
    row('interface', 'interface Go { readonly func go(c: shared Cell) }\nobject Wk impl Go {\n    val n: Int\n    readonly func go(c: shared Cell) { '
        + left + ' }\n}\nfunc on(g: Go, c: shared Cell) { g.go(c) }\n', 'run(func(c: shared Cell) { on(Wk(1), c) }, c)')
    row('init', 'object Wk {\n    val n: Int\n    init(c: shared Cell) {\n        self.n = 1\n        ' + left + '\n    }\n}\n',
        'run(func(c: shared Cell) {\n        val w = Wk(c)\n        println("{w.n}")\n    }, c)')
    row('generic', 'func ap[T](f: func(T) -> Void, x: T) { f(x) }\n', 'ap(lk, c)')
    row('second_step', f'func pass(f: {take}, c: shared Cell) {{ run(f, c) }}\n', 'pass(lk, c)')
    # What such a value captured is under its lock, and `c` is read after it.
    of = 'func of(b: shared Bx) -> threadsafe func() -> Void { return func() { b.put() } }\n'
    lv = 'func of(b: shared Bx) -> threadsafe func() -> Void { return func() { spawn("x") { b.put() println("x") } } }\n'
    for name, setup, call in (('hidden', 'val h = of(b)', 'h()'), ('hidden_field', 'val h = Hook(of(b))', 'h.f()'),
                              ('hidden_given', 'val h = of(b)', 'run(h)')):
        for into, key, decl in ((REJECT, 'leaving.', lv), (ACCEPT, 'ended.', of)):
            into[key + name] = program(B + HOOK + 'func run(f: threadsafe func() -> Void) { f() }\n' + decl, MADE + '\n' + setup,
                                       'val t = spawn("t") {\n    ' + call + '\n    return 1\n}', ends)

    # Where nothing beside the call names the function: only the type of the
    # value tells what it may be.
    held = 'threadsafe func(shared Bx) -> Void'
    for key, into, left in (('leaving.', REJECT, 'spawn("x") { b.put() }'), ('ended.', ACCEPT, 'b.put()')):
        base = B + 'func lk(b: shared Bx) { ' + left + ' }\n'
        kept = base + f'val kept: {held} = lk\n'
        jobs = base + f'val jobs = Channel[{held}](4)\n'
        t = 'val t = spawn("t") {\n    %s\n    return 1\n}'
        into[key + 'global'] = program(kept, MADE, t % 'kept(b)', ends)
        into[key + 'global_in_call'] = program(
            kept + 'func go(b: shared Bx, c: shared Cell) {\n    val t = spawn("t") {\n        kept(b)\n        return 1\n    }\n'
            '    await t\n    println("{rd(c)}")\n}\n', MADE, 'go(b, c)')
        into[key + 'sent'] = program(jobs, MADE, 'val p = spawn("p") {\n    jobs.send(lk)\n    return 1\n}\nawait p',
                                     t % 'val j = jobs.recv()\n    j(b)', ends)


def cells():
    for part in (ways, guards, locks, neighbours, parts, pools, many_locks, read_guards, channels, items, names, turns, interfaces, functions, leaving):
        part()
    out = [('reject', n, p) for n, p in REJECT.items()] + [('accept', n, p) for n, p in ACCEPT.items()]
    out += [('over', n, p) for n, p in OVER.items()] + [('gap', n, p) for n, (_, p) in GAPS.items()]
    return out + [('every', n, p) for n, p in EVERY.items()] + [('unmarked', n, p) for n, p in UNMARKED.items()]


def run(cmd, env=None, cwd=None):
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, cwd=cwd, env=dict(os.environ, **(env or {})))
    return r.returncode, r.stdout + r.stderr


def verdict(ironc, want, path, mode):
    rc, text = run([ironc, 'check', path] + [f'--borrow-check={mode}'])
    codes = sorted(set(re.findall(r'^error\[(E\d+)\]', text, re.M)))
    ok = rc == 0 if want in ('accept', 'gap', 'unmarked') else rc != 0 and codes == ['E0379']
    return ok, ','.join(codes) or ('accepted' if rc == 0 else f'exit {rc}')


def sanitized(ironc, want, path):
    """An unchecked build under ThreadSanitizer: three runs of a program with
    no race, up to twelve of one with a race, which a run may miss."""
    exe = path[:-5] + '.bin'
    rc, text = run([ironc, 'build', path, '--borrow-check=off', '-o', exe], {'IRON_CFLAGS': '-fsanitize=thread -g -O1'}, os.path.dirname(path))
    if rc != 0:
        # (The turns of a parallel `for` are checked by every build.)
        return want == 'reject' and 'E0379' in text, 'not built'
    racy, runs, seen = want in ('reject', 'gap'), 0, False
    while runs < (12 if racy else 3) and not seen:
        seen = 'data race' in run([exe])[1]
        runs += 1
    os.remove(exe)
    return seen == racy, f'{"a race" if seen else "no race"} in {runs} runs'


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
    jobs = []
    with tempfile.TemporaryDirectory(prefix='inner_lock_') as tmp:
        work = os.path.abspath(a.keep) if a.keep else tmp
        for i, (want, name, text) in enumerate(c for c in cells() if a.k in f'{c[0]}.{c[1]}'):
            os.makedirs(os.path.join(work, str(i)), exist_ok=True)
            path = os.path.join(work, str(i), f'{want}.{name}.iron')
            with open(path, 'w') as f:
                f.write(text)
            jobs += [(want, name, path, m) for m in (['tsan'] if a.tsan else MODES.get(want, ['on', 'strict']))
                     if not (a.tsan and want in MODES)]

        def one(j):
            want, _, path, mode = j
            return sanitized(ironc, want, path) if mode == 'tsan' else verdict(ironc, want, path, mode)
        with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
            answers = list(pool.map(one, jobs))
    wrong = 0
    for (want, name, _, mode), (ok, what) in zip(jobs, answers):
        wrong += not ok
        if a.list or not ok:
            fixed = f' (#{GAPS[name][0]} is fixed?)' if want == 'gap' and not ok else ''
            print(f'{"ok  " if ok else "FAIL"} {want} {name} [{mode}]: {what}{fixed}')
    print(f'inner_lock_matrix{"" if wrong else " OK"}: {len(jobs) - wrong} of {len(jobs)} answers as expected')
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
