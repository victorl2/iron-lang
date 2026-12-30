#!/usr/bin/env python3
"""What a function does through code that it does not name is in its summary
(#3934): the `drop` and `copy` blocks of the values it makes, those of what a
channel, a lock or a map it made still holds when it ends, and the `hash` and
`equals` of a key it gives to a `Set` or a `Map`.

`g` puts an `Acc` in such a value (DROPS, COPIES, HASHES, EQUALS), and the block
reads or writes it. In `task` cells a task calls `g` through a method and the
program beside it reads or writes the object through a global; in `global` cells
`g` gets the object from the global and is called beside a task that writes it.
Each cell is written once with the object that the global has, and once with one
of its own. MORE has the ways that fit no table, in `task` cells and in `each`
cells, where the task gives `g` by name to a method of a list. In `direct` cells
the code stands in the task, or beside it, with no `g`, and in `filled` cells a
callee puts the value in something that this code owns.

Where the two are one object and one side writes, the program must be E0379 (or
E0380) in `on` and `strict`. Every other program must be accepted, but for the
ones of OVER, which are refused though correct: when one of them is accepted the
test fails, so that it is taken off the list.

Usage: unnamed_code_matrix.py IRONC [-j N] [--part K/N] [--modes M,..] [--keep DIR] [CELL...]
"""
import argparse
import fnmatch
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
var cur = shared Acc(1)
func peek() -> Int { return cur.v }
func bump() { cur.v += 1 }
func add(a: shared Acc) { cur = a }
'''
HAS = '''object Has {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    BLOCK
}
'''
KEY = '''object Key impl Hashable {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    pure func hash() -> Int { return HASH }
    pure func equals(other: Hashable) -> Bool { EQ }
}
'''
READS = '{ if self.a.v == -1 { println("x") } }'
WRITES = '{ self.a.v += 1 }'
DROPS = {
    'local': 'val z = Has(a)',
    'var_after': 'var z = Has(shared Acc(5))\nz = Has(a)',
    'replaced': 'var z = Has(a)\nz = Has(shared Acc(5))',
    'temp': 'use(Has(a))',
    'temp_field': 'println("{Has(a).a.v == -7}")',
    'list': 'val z = [Has(a)]',
    'push': 'var z: [Has] = []\nz.push(Has(a))',
    'clear': 'var z: [Has] = []\nz.push(Has(a))\nz.clear()',
    'channel': 'val c = Channel[Has](1)\nc.send(Has(a))',
    'channel_recv': 'val c = Channel[Has](1)\nc.send(Has(a))\nval r = c.recv()',
    'mutex_new': 'val m = Mutex[Has](Has(a))',
    'mutex_set': 'val m = Mutex[Has](Has(shared Acc(2)))\nm.lock().set(Has(a))',
    'mutex_guard': 'val m = Mutex[Has](Has(shared Acc(2)))\nval g = m.lock()\ng.set(Has(a))',
    'rwlock': 'val m = RWLock[Has](Has(shared Acc(2)))\nm.write().set(Has(a))',
    'shared_mutex': 'val m = shared Mutex[Has](Has(a))',
    'map_value': 'var m = Map[Int, Has]()\nm.put(1, Has(a))',
    'handle': 'val z = shared Has(a)',
    'optional': 'val z: Has? = Has(a)',
    'tuple': 'val z = (1, Has(a))',
    'enum': 'val z = E.Some(Has(a))',
    'object': 'val z = Out(Has(a))',
    'made': 'val z = mk(a)',
    'closure': 'val z = Has(a)\nval f = func() -> Int { return 1 + z.a.v * 0 }\nval q = 2',
    'iface': 'val z: I = Has(a)',
    'chan_in_obj': 'val z = ChO()\nz.c.send(Has(a))',
    'chan_iface': 'val c = Channel[I](1)\nc.send(Has(a))',
    'chan_list': 'val c = Channel[[Has]](1)\nc.send([Has(a)])',
    'box': 'val z = Box[Has](Has(a))',
}
COPIES = {
    'copy': 'val z = y.copy()',
    'val': 'val z = y',
    'list': 'val z = [y]',
    'push': 'var z: [Has] = []\nz.push(y)',
    'field': 'val z = Out(y)',
    'chan': 'val c = Channel[Has](1)\nc.send(y)',
    'elem': 'val l = [y]\nval z = l[0]',
    'listcopy': 'val l = [y]\nval z = l.copy()',
    'filter': 'val l = [y]\nval z = l.filter(yes)',
    'loop': 'val l = [y]\nfor e in l { val q = e }',
    'mapvals': 'var m = Map[Int, Has]()\nm.put(1, y)\nval z = m.values()',
    'guard_get': 'val m = Mutex[Has](y)\nval z = m.lock().get()',
    'task': 'val t = spawn("i") {\n    val q = y\n    return 1\n}\nval r = await t',
    'ret': 'val z = same(y)',
}
# The set or map has an element first: an empty one is answered without a hash.
HASHES = {
    'add': 'var s = Set[Key]()\ns.add(Key(a))',
    'has': 'var s = Set[Key]()\ns.add(Key(shared Acc(5)))\nval q = s.has(Key(a))',
    'has_local': 'var s = Set[Key]()\ns.add(Key(shared Acc(5)))\nval k = Key(a)\nval q = s.has(k)',
    'remove': 'var s = Set[Key]()\ns.add(Key(shared Acc(5)))\nval q = s.remove(Key(a))',
    'put': 'var m = Map[Key, Int]()\nm.put(Key(a), 1)',
    'get': 'var m = Map[Key, Int]()\nm.put(Key(shared Acc(5)), 1)\nval q = m.get_or(Key(a), 1)',
    'find': 'var m = Map[Key, Int]()\nm.put(Key(shared Acc(5)), 1)\nval q = m.find(Key(a))',
    'mhas': 'var m = Map[Key, Int]()\nm.put(Key(shared Acc(5)), 1)\nval q = m.has(Key(a))',
    'mremove': 'var m = Map[Key, Int]()\nm.put(Key(shared Acc(5)), 1)\nval q = m.remove(Key(a))',
    'iface': 'var s = Set[Hashable]()\ns.add(Key(a))',
    'generic': 'addto(Key(a))',
    'field': 'var h = Hs()\nh.s.add(Key(a))',
}
EQUALS = {
    'add2': 'var s = Set[Key]()\ns.add(Key(a))\ns.add(Key(shared Acc(4)))',
    'stored': 'var s = Set[Key]()\ns.add(Key(a))\nval q = s.has(Key(shared Acc(4)))',
    'given': 'var s = Set[Key]()\ns.add(Key(shared Acc(4)))\nval q = s.has(Key(a))',
    'iface': 'var s = Set[Hashable]()\ns.add(Key(a))\nval q = s.has(Key(shared Acc(4)))',
}
EXTRA = '''object Out { val h: Has }
enum E { Some(Has), None }
func use(h: Has) {}
func yes(h: Has) -> Bool { return true }
func mk(a: shared Acc) -> Has { return Has(a) }
func same(h: Has) -> Has { return h }
'''
DROP_R = HAS.replace('BLOCK', 'drop ' + READS)
DROP_W = HAS.replace('BLOCK', 'drop ' + WRITES)
KEY_R = KEY.replace('HASH', 'self.a.v').replace('EQ', 'return false')
# (is it a race, the declarations, the body of `g`)
MORE = {
    'fill_ptr': (True, DROP_W + 'func fillc(c: shared Channel[Has], a: shared Acc) { c.send(Has(a)) }\n',
        'val c = shared Channel[Has](1)\n    fillc(c, a)'),
    'fill_nocopy': (True, DROP_W + 'func fillc(c: Channel[Has], a: shared Acc) { c.send(Has(a)) }\n',
        'val c = Channel[Has](1)\n    fillc(c, a)'),
    'fill_mutex': (True, DROP_W + 'func fillc(c: Mutex[Has], a: shared Acc) { c.lock().set(Has(a)) }\n',
        'val c = Mutex[Has](Has(shared Acc(1)))\n    fillc(c, a)'),
    'fill_guard': (True, DROP_W + 'func fillc(c: MutexGuard[Has], a: shared Acc) { c.set(Has(a)) }\n',
        'val c = Mutex[Has](Has(shared Acc(1)))\n    fillc(c.lock(), a)'),
    'fill_deep': (True, DROP_W + 'func f2(c: shared Channel[Has], h: Has) { c.send(h) }\nfunc fillc(c: shared Channel[Has], a: shared Acc) { f2(c, Has(a)) }\n',
        'val c = shared Channel[Has](1)\n    fillc(c, a)'),
    'mk_shared': (True, DROP_W + 'func mk(a: shared Acc) -> shared Channel[Has] {\n    val c = shared Channel[Has](1)\n    c.send(Has(a))\n    return c\n}\n',
        'val c = mk(a)'),
    'mk_mutex': (True, DROP_W + 'func mk(a: shared Acc) -> shared Mutex[Has] { return shared Mutex[Has](Has(a)) }\n',
        'val c = mk(a)'),
    'obj_put': (True, DROP_W + 'object Q {\n    val c: Channel[Has]\n    init() { self.c = Channel[Has](1) }\n    func put(a: shared Acc) { self.c.send(Has(a)) }\n}\n',
        'var q = Q()\n    q.put(a)'),
    'obj_put_sh': (True, DROP_W + 'object Q {\n    val c: Channel[Has]\n    init() { self.c = Channel[Has](1) }\n    func put(a: shared Acc) { self.c.send(Has(a)) }\n}\n',
        'val q = shared Q()\n    q.put(a)'),
    'obj_init': (True, DROP_W + 'object Q {\n    val c: Channel[Has]\n    init(a: shared Acc) {\n        self.c = Channel[Has](1)\n        self.c.send(Has(a))\n    }\n}\n',
        'val q = Q(a)'),
    'iface_put': (True, DROP_W + 'interface P { func put(a: shared Acc) }\nobject Q impl P {\n    val c: Channel[Has]\n    init() { self.c = Channel[Has](1) }\n    func put(a: shared Acc) { self.c.send(Has(a)) }\n}\n',
        'var q: P = Q()\n    q.put(a)'),
    'weak_guard': (True, DROP_W,
        'val m = shared Mutex[Has](Has(shared Acc(1)))\n    val w = m\n    val g = w.lock()\n    g.set(Has(a))'),
    'lambda_send': (True, DROP_W,
        'val c = shared Channel[Has](1)\n    val f = func() { c.send(Has(a)) }\n    f()'),
    'task_send': (True, DROP_W,
        'val c = shared Channel[Has](1)\n    val t = spawn("s") {\n        c.send(Has(a))\n        return 1\n    }\n    val r = await t'),
    'early': (True, DROP_R,
        'val z = Has(a)\n    if z.a.weak().shared() != null { return }'),
    'loop_push': (True, DROP_W,
        'var z: [Has] = []\n    for i in range(3) { z.push(Has(a)) }'),
    'field_late': (True, DROP_W + 'object Bx {\n    var h: Has?\n    init() { self.h = null }\n}\n',
        'var z = Bx()\n    z.h = Has(a)'),
    'nested_handle': (True, DROP_W + 'object Bx {\n    var h: Has?\n    init() { self.h = null }\n}\n',
        'val z = shared Bx()\n    val y = z\n    y.h = Has(a)'),
    'map_key_drop': (True, 'object Key impl Hashable {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    drop { self.a.v += 1 }\n    pure func hash() -> Int { return 1 }\n    pure func equals(other: Hashable) -> Bool { return false }\n}\n',
        'var s = Set[Key]()\n    s.add(Key(a))'),
    'map_copy': (True, KEY_R,
        'var s = Set[Key]()\n    s.add(Key(shared Acc(2)))\n    val k = Key(a)\n    var u = s.copy()\n    u.add(k)'),
    'nested_key': (True, KEY_R + 'object K2 impl Hashable {\n    val k: Key\n    init(k: Key) { self.k = k }\n    pure func hash() -> Int { return self.k.hash() }\n    pure func equals(other: Hashable) -> Bool { return false }\n}\n',
        'var s = Set[K2]()\n    s.add(K2(Key(a)))'),
    'set_of_shared_param': (True, KEY_R + 'func put(var s: Set[Key], a: shared Acc) { s.add(Key(a)) }\n',
        'var s = Set[Key]()\n    s.add(Key(a))'),
    'iface_hash_inner': (True, KEY_R,
        'var m = Map[Hashable, Int]()\n    m.put(Key(a), 1)'),
    'hash_helper': (True, 'object Key impl Hashable {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    pure func hash() -> Int { return deep(self.a) }\n    pure func equals(other: Hashable) -> Bool { return false }\n}\nfunc deep(a: shared Acc) -> Int { return a.v }\n',
        'var s = Set[Key]()\n    s.add(Key(a))'),
    'hash_list': (True, 'object Key impl Hashable {\n    val a: [shared Acc]\n    init(a: shared Acc) { self.a = [a] }\n    pure func hash() -> Int { return self.a[0].v }\n    pure func equals(other: Hashable) -> Bool { return false }\n}\n',
        'var s = Set[Key]()\n    s.add(Key(a))'),
    'hash_none': (False, 'object Key impl Hashable {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    pure func hash() -> Int { return 3 }\n    pure func equals(other: Hashable) -> Bool { return false }\n}\n',
        'var s = Set[Key]()\n    s.add(Key(a))'),
    'drop_other': (False, 'object Has {\n    val a: shared Acc\n    val n: Int\n    init(a: shared Acc) { self.a = a\n        self.n = 3 }\n    drop { if self.n == -1 { println("x") } }\n}\n',
        'val z = Has(a)'),
    'drop_chan_other': (False, 'object Has {\n    val a: shared Acc\n    val n: Int\n    init(a: shared Acc) { self.a = a\n        self.n = 3 }\n    drop { if self.n == -1 { println("x") } }\n}\n',
        'val c = Channel[Has](1)\n    c.send(Has(a))'),
    'drop_fresh': (False, DROP_R,
        'val z = Has(shared Acc(3))'),
    'drop_two': (False, DROP_R + 'object B2 { val b: shared Acc }\n',
        'val z = Has(shared Acc(1))\n    val y = B2(a)'),
    'chan_fresh': (False, DROP_R,
        'val c = Channel[Has](1)\n    c.send(Has(shared Acc(2)))\n    val k = a'),
    'set_fresh': (False, KEY_R,
        'var s = Set[Key]()\n    s.add(Key(shared Acc(1)))\n    val k = a'),
    'cond_drop': (True, DROP_W,
        'var z: Has? = null\n    if a.weak().shared() != null { z = Has(a) }'),
    'take_out': (True, DROP_W,
        'var z = [Has(a)]\n    val y = z.take()'),
    'swap': (True, DROP_W,
        'var z = [Has(shared Acc(1))]\n    z[0] = Has(a)'),
    'in_match': (True, DROP_W + 'enum E { Some(Has), None }\n',
        'val z = E.Some(Has(a))\n    match z {\n        E.Some(h) -> { println("m") }\n        E.None -> { println("n") }\n    }'),
    'defer_drop': (True, DROP_R,
        'defer println("x")\n    val z = Has(a)'),
    'tuple_destr': (True, DROP_W,
        'val (p, q) = (1, Has(a))'),
    'drop_calls': (True, 'object Has {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    drop { look(self.a) }\n}\nfunc look(a: shared Acc) { if a.v == -1 { println("x") } }\n',
        'val z = Has(a)'),
    'drop_nested': (True, DROP_R + 'object O2 {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    drop { val z = Has(self.a) }\n}\n',
        'val z = O2(a)'),
    'drop_nested_chan': (True, DROP_W + 'object O2 {\n    val a: shared Acc\n    init(a: shared Acc) { self.a = a }\n    drop {\n        val c = Channel[Has](1)\n        c.send(Has(self.a))\n    }\n}\n',
        'val z = O2(a)'),
    'recursive': (True, DROP_R,
        'val z = Has(a)\n    if a.weak().shared() == null { g(a) }'),
}
# Values that come out of a call: made by an `init` with a name, and stored into
# what a call returns. Some have no block or hash: the call itself was not seen.
OF = 'object Has {\n    val a: shared Acc\n    init of(a: shared Acc) { self.a = a }\n    BLOCK\n}\n'
OF_W = OF.replace('BLOCK', 'drop ' + WRITES)
BX = 'object Bx {\n    var h: Has?\n    init() { self.h = null }\n}\n'
SAME = 'func same[T](q: shared T) -> shared T { return q }\n'
QU = 'object Q {\n    val c: Channel[Has]\n    init() { self.c = Channel[Has](4) }\n    func put(a: shared Acc) { self.c.send(Has(a)) }\n}\n'
AB = 'object B1 {\n    var h: shared Acc\n    init(h: shared Acc) { self.h = h }\n}\n'
MORE.update({
    'of_drop': (True, OF_W, 'val z = Has.of(a)'),
    'of_field': (True, OF.replace('    BLOCK\n', ''), 'val z = Has.of(a)\n    z.a.v += 1'),
    'of_none': (False, OF.replace('    BLOCK\n', ''), 'val z = Has.of(a)'),
    'of_copy': (True, OF.replace('BLOCK', 'copy ' + WRITES), 'val z = Has.of(a)\n    val y = z'),
    'of_list': (True, OF_W, 'val z = [Has.of(a)]'),
    'of_shared': (True, OF_W, 'val z = shared Has.of(a)'),
    'of_chan': (True, OF_W, 'val c = Channel[Has](1)\n    c.send(Has.of(a))'),
    'of_returned': (True, OF_W + 'func mk(a: shared Acc) -> Has { return Has.of(a) }\n', 'val z = mk(a)'),
    'of_key': (True, KEY_R.replace('init(', 'init of('), 'var s = Set[Key]()\n    s.add(Key.of(a))'),
    'of_body': (True, 'object Has {\n    val n: Int\n    init of(a: shared Acc) {\n        a.v += 1\n        self.n = 1\n    }\n}\n',
        'val z = Has.of(a)'),
    'of_body_local': (True, DROP_W + 'object Wr {\n    val n: Int\n    init of(a: shared Acc) {\n        val h = Has(a)\n        self.n = 1\n    }\n}\n',
        'val z = Wr.of(a)'),
    'result_field': (True, DROP_W + BX + SAME, 'val q = shared Bx()\n    same(q).h = Has(a)'),
    'result_plain': (True, AB + SAME, 'val q = shared B1(shared Acc(1))\n    same(q).h = a\n    q.h.v += 1'),
    'result_other': (False, AB + SAME, 'val q = shared B1(shared Acc(1))\n    val r = shared B1(shared Acc(1))\n    same(r).h = a\n    q.h.v += 1'),
    'result_map': (True, AB, 'var m = Map[Int, shared B1]()\n    m.put(1, shared B1(shared Acc(1)))\n    m.get(1).h = a\n    m.get(1).h.v += 1'),
    'result_put': (True, DROP_W + QU + SAME, 'val q = shared Q()\n    same(q).put(a)'),
    'result_map_put': (True, DROP_W + QU, 'var m = Map[Int, shared Q]()\n    m.put(1, shared Q())\n    m.get(1).put(a)'),
    'result_lock': (True, DROP_W + SAME, 'val m = shared Mutex[Has](Has(shared Acc(1)))\n    same(m).lock().set(Has(a))'),
    'result_list': (True, DROP_W + SAME, 'val l = shared [Has(shared Acc(1))]\n    same(l).push(Has(a))'),
    'result_fresh': (True, DROP_W + BX + 'func mk() -> shared Bx { return shared Bx() }\n', 'mk().h = Has(a)'),
    'result_recv': (True, DROP_W + BX, 'val m = Channel[shared Bx](1)\n    val b = shared Bx()\n    m.send(b)\n    m.recv().h = Has(a)'),
    'result_given': (True, DROP_W + QU + 'func fl(q: shared Q, a: shared Acc) { q.put(a) }\n',
        'val l = [shared Q()]\n    fl(l.get(0), a)'),
    'result_getter': (True, DROP_W + 'object H2 {\n    val c: shared Channel[Has]\n    init() { self.c = shared Channel[Has](1) }\n    readonly func ch() -> shared Channel[Has] { return self.c }\n}\nfunc fl(c: shared Channel[Has], a: shared Acc) { c.send(Has(a)) }\n',
        'val h = H2()\n    fl(h.ch(), a)'),
    'closure_put': (True, DROP_W + QU, 'val l = [shared Q()]\n    l.forEach(func(q: shared Q) { q.put(a) })'),
    'closure_key': (True, KEY_R, 'var s = Set[Key]()\n    s.add(Key(shared Acc(1)))\n    val f = func(k: Key) { s.add(k) }\n    f(Key(a))'),
})
HOLDER = '''object W {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    func go() { g(self.a) }
}
'''
TASK = '''func main() {
    var sum = 0
    val o = shared Acc(1)
    ADD
    val w = shared W(o)
    val t = spawn("t") {
        for i in range(3000) { w.go() }
        return 1
    }
    for i in range(200000) { BESIDE }
    println("{await t} {sum} {o.v}")
}
'''
GLOBAL = '''func main() {
    val o = shared Acc(1)
    ADD
    val t = spawn("t") {
        for i in range(200000) { o.v += 1 }
        return 1
    }
    for i in range(3000) { g() }
    println("{await t} {o.v}")
}
'''


def indent(text):
    return text.replace('\n', '\n    ')


def types_of(kind, does, body):
    """The declarations of the values that `body` makes."""
    if kind == 'hash':
        return (KEY.replace('HASH', 'self.a.v').replace('EQ', 'return false') +
                'func addto[K: Hashable](k: K) {\n    var s = Set[K]()\n    s.add(k)\n}\n'
                'object Hs {\n    var s: Set[Key]\n    init() { self.s = Set[Key]() }\n}\n')
    if kind == 'equals':
        return KEY.replace('HASH', '7').replace('EQ', 'if other is Key { return self.a.v == other.a.v }\n    return false')
    text = HAS.replace('BLOCK', kind + ' ' + (WRITES if does == 'write' else READS)) + EXTRA
    if '[I]' in body or ': I ' in body:
        text = text.replace('object Has {', 'interface I { func id() -> Int }\nobject Has impl I {\n'
                            '    func id() -> Int { return 1 }')
    if 'ChO' in body:
        text += 'object ChO {\n    val c: Channel[Has]\n    init() { self.c = Channel[Has](1) }\n}\n'
    return text


def task_program(decls, body, beside, same):
    return (HEAD + decls + 'func g(a: shared Acc) {\n    ' + indent(body) + '\n}\n' + HOLDER +
            TASK.replace('ADD', 'add(o)' if same else '').replace('BESIDE', beside))


def global_program(decls, body, same):
    return (HEAD + decls + 'func g() {\n    val a = cur\n    ' + indent(body) + '\n}\n' +
            GLOBAL.replace('ADD', 'add(o)' if same else ''))


# `g` is given by name to a method of a list in the task.
EACH = '''object L {
    val l: [shared Acc]
    init(o: shared Acc) { self.l = [o] }
}
func main() {
    val o = shared Acc(1)
    val b = shared L(ELEM)
    val t = spawn("t") {
        for i in range(3000) { b.l.forEach(g) }
        return 1
    }
    for i in range(200000) { o.v += 1 }
    println("{await t} {o.v}")
}
'''


def each_program(decls, body, same):
    return (HEAD + decls + 'func g(a: shared Acc) {\n    ' + indent(body) + '\n}\n' +
            EACH.replace('ELEM', 'o' if same else 'shared Acc(1)'))


# The same code written in the task itself (`task`), or beside one (`main`).
GETS = '''object W {
    val a: shared Acc
    init(a: shared Acc) { self.a = a }
    readonly func get_a() -> shared Acc { return self.a }
METHODS}
'''
DIRECT = '''func main() {
    val o = shared Acc(1)
    ADD
    val w = shared W(o)
    val t = spawn("t") {
        for i in range(200000) { TASK }
        return 1
    }
    for i in range(200000) { MAIN }
    println("{await t} {o.v}")
}
'''


def direct_program(decls, holder, body, side, same):
    mine = '\n            ' + body.replace('\n', '\n            ') + '\n        '
    return (HEAD + decls + holder + DIRECT.replace('ADD', 'add(o)' if same else '')
            .replace('TASK', mine if side == 'task' else 'bump()').replace('MAIN', mine if side == 'main' else 'bump()'))


# What the code there owns, filled by a callee with a value whose block uses the
# object: the type, how it is made, how it is filled.
FILLED = {
    'chan': ('shared Channel[Has]', 'val c = shared Channel[Has](1)', 'c.send(Has(self.a))'),
    'plain_chan': ('Channel[Has]', 'val c = Channel[Has](1)', 'c.send(Has(self.a))'),
    'mutex': ('Mutex[Has]', 'val c = Mutex[Has](Has(shared Acc(1)))', 'c.lock().set(Has(self.a))'),
    'shared_mutex': ('shared Mutex[Has]', 'val c = shared Mutex[Has](Has(shared Acc(1)))', 'c.lock().set(Has(self.a))'),
    'shared_list': ('shared [Has]', 'val c = shared [Has(shared Acc(1))]', 'c.push(Has(self.a))'),
    'list': ('[Has]', 'var c = [Has(shared Acc(1))]', 'c.push(Has(self.a))'),
    'field': ('shared Bx', 'val c = shared Bx()', 'c.h = Has(self.a)'),
    'chan_field': ('shared Q', 'val c = shared Q()', 'c.put(self.a)'),
}


def filled_cells():
    for does, block in (('read', DROP_R), ('write', DROP_W)):
        for name, (ty, make, fill) in FILLED.items():
            c = ('var c: ' if ty[0] == '[' else 'c: ') + ty
            method = GETS.replace('METHODS', '    func pour(%s) { %s }\n' % (c, fill))
            ways = {
                'method': (method, make + '\nw.pour(c)'),
                'function': (GETS.replace('METHODS', '') + 'func pour(%s, w: shared W) { %s }\n' %
                             (c, fill.replace('self', 'w')), make + '\npour(c, w)'),
                'deep': (method + 'func more(%s, w: shared W) { w.pour(c) }\n' % c, make + '\nmore(c, w)'),
            }
            if ty.startswith('shared'):
                ways['returned'] = (GETS.replace('METHODS', '    func mk() -> %s {\n        %s\n        %s\n        return c\n    }\n' %
                                                 (ty, make, fill)), 'val c = w.mk()')
            for way, (holder, body) in ways.items():
                for side in ('task', 'main'):
                    # (Beside a task that writes the global, any `Acc` from a call may be its object.)
                    for same in (True, False) if side == 'task' else (True,):
                        yield ('.'.join(('filled', does, name, way, side, 'same' if same else 'own')),
                               direct_program(block + BX + QU, holder, body, side, same), same)


# A global that the block of a value or a `hash` reads by its name: `val cur`.
NAMED = '''func main() {
    val o = shared Acc(1)
    val t = spawn("t") {
        for i in range(3000) { g(o) }
        return 1
    }
    for i in range(200000) { bump() }
    println("{await t} {o.v}")
}
'''
BY_NAME = {
    'drop': (DROP_R, 'val z = Has(a)'),
    'drop_chan': (DROP_R, 'val c = Channel[Has](1)\nc.send(Has(a))'),
    'copy': (DROP_R.replace('drop {', 'copy {'), 'val z = Has(a)\nval y = z'),
    'hash': (KEY_R, HASHES['add']),
    'map_hash': (KEY_R, HASHES['put']),
}

# Refused though correct. `box`: what a `Box` holds is not followed. `chan_in_obj`,
# `guard_get`, `channel_recv`: what comes out of a lock or a channel of the function
# is taken to be written. `lambda_send`, `task_send`, `closure_*`: an object a
# closure or a task sends or keeps. `each.*.same`: a walk of a list uses its elements,
# as `for a in b.l { g(a) }` does. `filled`: a list given as `var`, and what a block
# writes that is replaced in a lock. `fill_deep`, `closure_put`: what a function
# sends on a channel it was given is not used after it, and here `Has(a)` ends in
# the caller, or a closure sends one more; `c.send(h)` in its place is refused too.
OVER = [
    'task.drop.box.read.writes.own', 'task.drop.box.write.*.own', 'task.drop.channel_recv.read.reads.same',
    '*.drop.chan_in_obj.*.own', 'task.drop.chan_in_obj.read.reads.same',
    '*.copy.guard_get.*.own', 'task.copy.guard_get.read.reads.same', 'global.copy.task.write.writes.own',
    '*.lambda_send.own', '*.task_send.own', 'more.closure_key.own',
    'each.hash_none.same', 'each.drop_[!f]*.same', 'each.chan_fresh.same', 'each.set_fresh.same',
    'each.of_none.same', 'each.result_other.same',
    'filled.write.*mutex.[!r]*.own', '*.fill_deep.own', '*.closure_put.own',
]


def cells():
    out = {}
    for kind, table in (('drop', DROPS), ('copy', COPIES), ('hash', HASHES), ('equals', EQUALS)):
        for how, body in table.items():
            if kind == 'copy':
                body = 'val y = Has(a)\n' + body
            for does in ('read', 'write') if kind in ('drop', 'copy') else ('read',):
                decls = types_of(kind, does, body)
                for origin in ('same', 'own'):
                    same = origin == 'same'
                    for beside, does_beside in (('reads', 'sum += peek()'), ('writes', 'bump()')):
                        out['.'.join(('task', kind, how, does, beside, origin))] = (
                            task_program(decls, body, does_beside, same), same and 'write' in does + beside)
                    out['.'.join(('global', kind, how, does, 'writes', origin))] = (
                        global_program(decls, body, same), same)
    for name, (race, decls, body) in MORE.items():
        body = body.replace('\n    ', '\n')
        out['more.' + name + '.same'] = (task_program(decls, body, 'bump()', True), race)
        out['more.' + name + '.own'] = (task_program(decls, body, 'bump()', False), False)
        out['each.' + name + '.same'] = (each_program(decls, body, True), race)
        out['each.' + name + '.own'] = (each_program(decls, body, False), False)
    for kind, table in (('drop', DROPS), ('copy', COPIES), ('hash', HASHES), ('equals', EQUALS)):
        for how, body in table.items():
            if 'return' in body:
                continue
            body = 'val a = w.get_a()\n' + ('val y = Has(a)\n' if kind == 'copy' else '') + body
            for side in ('task', 'main'):
                for does in ('read', 'write') if kind in ('drop', 'copy') else ('read',):
                    out['.'.join(('direct', kind, how, does, side))] = (
                        direct_program(types_of(kind, does, body), GETS.replace('METHODS', ''), body, side, True), True)
    for name, text, race in filled_cells():
        out[name] = (text, race)
    named = HEAD.replace('var cur', 'val cur').replace('func add(a: shared Acc) { cur = a }\n', '')
    for name, (decls, body) in BY_NAME.items():
        g = 'func g(a: shared Acc) {\n    ' + indent(body) + '\n}\n'
        out['named.' + name] = (named + decls.replace('self.a.v', 'cur.v') + g + NAMED, True)
        out['named.' + name + '.not'] = (named + decls.replace('self.a.v', '7') + g + NAMED, False)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--part', default='1/1')
    ap.add_argument('--modes', default='on,strict,off')
    ap.add_argument('--keep')
    ap.add_argument('cells', nargs='*')
    args = ap.parse_intermixed_args()
    todo = {n: c for n, c in cells().items() if not args.cells or any(fnmatch.fnmatch(n, p) for p in args.cells)}
    part, parts = (int(x) for x in args.part.split('/'))
    todo = dict(list(todo.items())[part - 1::parts])
    with tempfile.TemporaryDirectory() as tmp:
        where = args.keep or tmp
        os.makedirs(where, exist_ok=True)

        def check(item):
            name, (text, race) = item
            path = os.path.join(where, ('bad_' if race else 'ok_') + name.replace('.', '-') + '.iron')
            with open(path, 'w') as f:
                f.write(text)
            wrong = []
            for mode in args.modes.split(','):
                over = not race and any(fnmatch.fnmatch(name, p) for p in OVER)
                want = 'refused' if mode != 'off' and (race or over) else 'accepted'
                r = subprocess.run([args.ironc, 'check', '--borrow-check=' + mode, path], capture_output=True, text=True,
                                   timeout=120)
                said = r.stdout + r.stderr
                codes = set(re.findall(r'error\[(E\d+)\]', said))
                got = 'broken' if codes - {'E0379', 'E0380'} or (r.returncode != 0) != bool(codes) else \
                    'refused' if codes else 'accepted'
                if got != want:
                    wrong.append(f'{name} ({mode}): expected {want}, got {got}\n{said[:600]}')
            return wrong

        with ThreadPoolExecutor(args.j) as pool:
            bad = [w for ws in pool.map(check, todo.items()) for w in ws]
    for w in bad[:100]:
        print(w)
    print(f'{len(todo)} programs, {len(bad)} wrong')
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
