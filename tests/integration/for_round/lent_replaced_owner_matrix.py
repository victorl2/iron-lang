#!/usr/bin/env python3
"""A call that is lent the variable of a loop over an array never reads an
object declared `nocopy` that ended under it with the value that owned it
(#3234).

The element left its array by value during the round and was stored in
something that owns it: behind a list, a map, a `Box`, a handle, a lock, a
channel, a closure, in an interface value, an enum, an optional. The call
then replaces a value as a whole, and nothing says where the object lay. The
model is one sentence: the program stops when the object ends with the value
that is replaced, and runs otherwise.

  holder   where the object goes, and the assignments: see HOLDERS and
           IFACES. `own` replaces the value the object ends with, `other` a
           value beside it, or a handle that is not the last one
  kind     an object that owns memory (`text`) or only numbers (`number`);
           for an interface, a `large` implementor lies in a cell of its own
  target   chosen when the program runs: `own`, `other`, or `none`

  lent_replaced_owner_matrix.py IRONC WORKDIR [-j N] [--list]
                   [--only SUBSTRING] [--stride N] [--valgrind]
"""
import itertools
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''nocopy object Conn {
    val id: Int
    var open: Bool
%(field)s    init(i: Int) {
        self.id = i
        self.open = true
%(set)s    }
}
interface Named { readonly func nm() -> Int }
object H impl Named {
    var c: Conn
%(pad)s    init(i: Int) {
        self.c = Conn(i)
%(padset)s    }
    readonly func nm() -> Int { return self.c.id }
}
object S impl Named {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func nm() -> Int { return self.n }
}
object R {
    var xs: [H; <= 3]
    init(i: Int) { self.xs = [H(i), H(i + 1)] }
}
object Bx {
    var r: R
    var rr: [R]
    init(i: Int) {
        self.r = R(i)
        self.rr = [R(i)]
    }
}
'''
TAIL = '''var rs: [R] = [R(10), R(20)]
var target = "none"
func use(p: H, f: func() -> Void) -> Int {
    f()
    return p.c.id
}
func move_out() {
    %(move)s
}
func own() {
    %(own)s
}
func other() {
    %(other)s
}
func main(args: [String]) {
    target = args[args.len() - 1]
    println("{S(1).nm()}")
    for x in rs[0].xs {
        move_out()
        val got = use(x, func() {
            if target == "own" { own() }
            if target == "other" { other() }
        })
        println("read {got}")
        break
    }
    println("end")
}
'''
FUNC = 'func() -> Int { return 7 }'
CAPTURE = '''var g = rs.remove(0)
    %s = func() -> Int {
        g.xs[1].c.open = false
        return g.xs[0].c.id
    }'''
BAG = 'object Bag {\n    var l: [R]\n    init() { self.l = [R(1)] }\n}\n'
BAGN = 'object Bag {\n    var a: Int\n    var l: [R]\n    init(i: Int) {\n        self.a = i\n        self.l = [R(i)]\n    }\n}\n'

OW = 'object Ow {\n    var l: [R]\n    init(i: Int) { self.l = [R(i)] }\n    drop { println("dropped") }\n}\n'

# name -> (declarations, the store, the assignment that ends it, another one)
HOLDERS = {
    'list': ('var k: [R] = [R(1), R(2)]', 'k[0] = rs.remove(0)', 'k = [R(99)]', 'k[1] = R(99)'),
    'lists': ('var k: [[R]] = [[R(1)], [R(2)]]', 'k[0][0] = rs.remove(0)', 'k[0] = [R(99)]', 'k[1] = [R(99)]'),
    'listcall': ('var k: [[R]] = [[R(1)], [R(2)]]\nfunc at(i: Int) -> Int { return i }', 'k[0][0] = rs.remove(0)',
                 'k[at(0)] = [R(99)]', 'k[at(1)] = [R(99)]'),
    'unchecked': ('var k: [[R]] = [[R(1)], [R(2)]]', 'k[0][0] = rs.remove(0)', 'k.set_unchecked(0, [R(99)])',
                  'k.set_unchecked(1, [R(99)])'),
    'fixed': ('var k: [[R]?; 2] = [[R(1)], [R(2)]]', 'k[0] = [rs.remove(0)]', 'k[0] = null', 'k[1] = null'),
    'some': ('var k: [[R]; <= 3] = [[R(1)], [R(2)]]', 'k[0][0] = rs.remove(0)', 'k.clear()', 'k[1] = [R(99)]'),
    'columns': (BAGN + 'var k: [Bag, layout: soa] = [Bag(1), Bag(2)]', 'k[1].l[0] = rs.remove(0)', 'k[1] = Bag(99)',
                'k[0] = Bag(99)'),
    'columnswhole': (BAGN + 'var k: [Bag, layout: soa] = [Bag(1), Bag(2)]', 'k[1].l[0] = rs.remove(0)', 'k = [Bag(99)]',
                     'k[0] = Bag(99)'),
    'columnsfield': (BAGN + 'var k: [Bag, layout: soa] = [Bag(1), Bag(2)]', 'k[1].l[0] = rs.remove(0)', 'k[1].l = [R(99)]',
                     'k[0].l = [R(99)]'),
    'var': ('var k: [[R]] = [[R(1)], [R(2)]]\nfunc set(var r: [R]) { r = [R(99)] }', 'k[0][0] = rs.remove(0)', 'set(k[0])',
            'set(k[1])'),
    'view': ('var k: [[R]] = [[R(1)], [R(2)]]\nfunc set(v: ViewMut[[R]], i: Int) { v[i] = [R(99)] }',
             'k[0][0] = rs.remove(0)', 'set(k.view_mut(), 0)', 'set(k.view_mut(), 1)'),
    'field': ('var k: Bx = Bx(1)', 'k.rr[0] = rs.remove(0)', 'k.rr = [R(99)]', 'k.r = R(99)'),
    'object': ('var k: Bx = Bx(1)\nvar o: Bx = Bx(2)', 'k.rr[0] = rs.remove(0)', 'k = Bx(99)', 'o = Bx(99)'),
    'method': (BAG.replace('init() { self.l = [R(1)] }',
                           'init() { self.l = [R(1)] }\n    func again() { self.l = [R(99)] }')
               + 'var k: Bag = Bag()\nvar o: Bag = Bag()', 'k.l[0] = rs.remove(0)', 'k.again()', 'o.again()'),
    'generic': ('object G[T] {\n    var l: [T]\n    init() { self.l = [] }\n}\nvar k: G[R] = G[R]()\nvar o: G[R] = G[R]()',
                'k.l.push(rs.remove(0))', 'k = G[R]()', 'o = G[R]()'),
    'map': ('var k: Map[Int, R] = Map[Int, R]()', 'k.put(1, rs.remove(0))\n    k.put(2, R(2))', 'k.put(1, R(99))',
            'k.put(2, R(99))\n    k.put(3, R(98))'),
    'mapwhole': ('var k: Map[Int, R] = Map[Int, R]()\nvar o: Map[Int, R] = Map[Int, R]()', 'k.put(1, rs.remove(0))',
                 'k = Map[Int, R]()', 'o = Map[Int, R]()'),
    'maplist': ('var k: Map[String, [R]] = Map[String, [R]]()', 'k.put("a", [rs.remove(0)])\n    k.put("b", [])',
                'k.put("a", [])', 'k.put("b", [R(99)])'),
    'mapmap': ('var k: Map[String, Map[Int, R]] = Map[String, Map[Int, R]]()',
               'var i = Map[Int, R]()\n    i.put(3, rs.remove(0))\n    k.put("a", i.take())', 'k.put("a", Map[Int, R]())',
               'k.put("b", Map[Int, R]())'),
    'box': ('var k: Box[R] = Box(R(1))\nvar o: Box[R] = Box(R(2))', 'k = Box(rs.remove(0))', 'k = Box(R(99))',
            'o = Box(R(99))'),
    'boxopt': ('var k: Box[R]? = null\nvar o: Box[R]? = Box(R(2))', 'k = Box(rs.remove(0))', 'k = null', 'o = null'),
    'boxfield': ('var k: Box[Bx] = Box(Bx(1))', 'k.unwrap().rr[0] = rs.remove(0)', 'k.unwrap().rr = [R(99)]',
                 'k.unwrap().r = R(99)'),
    'handle': ('var k: shared Bx = shared Bx(1)\nvar o: shared Bx = shared Bx(2)', 'k.r = rs.remove(0)',
               'k = shared Bx(99)', 'o = shared Bx(99)'),
    'handles': ('var k: shared Bx = shared Bx(1)\nvar o: shared Bx = shared Bx(2)', 'k.r = rs.remove(0)\n    o = k',
                'k = shared Bx(98)\n    o = shared Bx(99)', 'k = shared Bx(99)'),
    'handlepair': ('var k: (shared Bx, shared Bx) = (shared Bx(1), shared Bx(2))\nvar o: shared Bx = shared Bx(3)',
                   'val h = shared Bx(1)\n    h.r = rs.remove(0)\n    k = (h, h)', 'k = (shared Bx(98), shared Bx(99))',
                   'o = shared Bx(99)'),
    'handlefield': ('var k: shared Bx = shared Bx(1)', 'k.rr[0] = rs.remove(0)', 'k.rr = [R(99)]', 'k.r = R(99)'),
    'handlelist': ('var k: shared [R] = shared [R(1)]\nvar o: shared [R] = shared [R(1)]', 'k[0] = rs.remove(0)',
                   'k = shared [R(99)]', 'o = shared [R(99)]'),
    'weak': ('var k: shared Bx = shared Bx(1)\nvar o: weak Bx = weak null', 'k.r = rs.remove(0)\n    o = k.weak()',
             'k = shared Bx(99)', 'o = weak null'),
    'mutex': ('var k: Mutex[R] = Mutex(R(1))\nvar o: Mutex[R] = Mutex(R(1))', 'k = Mutex(rs.remove(0))', 'k = Mutex(R(99))',
              'o = Mutex(R(99))'),
    'mutexset': ('var k: Mutex[R] = Mutex(R(1))\nvar o: Mutex[R] = Mutex(R(1))', 'k = Mutex(rs.remove(0))',
                 'val g = k.lock()\n    g.set(R(99))', 'val g = o.lock()\n    g.set(R(99))'),
    'rwlock': ('var k: RWLock[R] = RWLock(R(1))\nvar o: RWLock[R] = RWLock(R(1))', 'k = RWLock(rs.remove(0))',
               'k = RWLock(R(99))', 'o = RWLock(R(99))'),
    'rwlockset': ('var k: RWLock[R] = RWLock(R(1))\nvar o: RWLock[R] = RWLock(R(1))', 'k = RWLock(rs.remove(0))',
                  'val g = k.write()\n    g.set(R(99))', 'val g = o.write()\n    g.set(R(99))'),
    'channel': ('var k: Channel[R] = Channel[R](4)\nvar o: Channel[R] = Channel[R](4)', 'k.send(R(5))\n    k.send(rs.remove(0))',
                'k = Channel[R](4)', 'o = Channel[R](4)'),
    'tuple': ('var k: ([R], Int) = ([R(1)], 1)\nvar o: ([R], Int) = ([R(1)], 1)', 'k = ([rs.remove(0)], 2)', 'k = ([], 3)',
              'o = ([], 3)'),
    'optional': ('var k: [R]? = null\nvar o: [R]? = [R(2)]', 'k = [rs.remove(0)]', 'k = null', 'o = null'),
    'narrowed': ('var k: Bx? = null\nvar o: Bx? = Bx(3)', 'var b = Bx(1)\n    b.r = rs.remove(0)\n    k = b.take()',
                 'if k != null { k = Bx(99) }', 'if o != null { o = Bx(99) }'),
    'enum': ('enum E {\n    N,\n    L([R]),\n    B(Box[R], Int),\n}\nvar k: E = E.N\nvar o: E = E.L([R(2)])',
             'k = E.L([rs.remove(0)])', 'k = E.N', 'o = E.N'),
    'enumbox': ('enum E {\n    N,\n    L([R]),\n    B(Box[R], Int),\n}\nvar k: E = E.N\nvar o: E = E.L([R(2)])',
                'k = E.B(Box(rs.remove(0)), 1)', 'k = E.N', 'o = E.N'),
    'tree': ('object Nd {\n    var r: [R]\n    var kids: [Nd]\n    init() {\n        self.r = []\n        self.kids = []\n    }\n}\n'
             'var k: Nd = Nd()\nvar o: Nd = Nd()',
             'var a = Nd()\n    var b = Nd()\n    b.r.push(rs.remove(0))\n    a.kids.push(b.take())\n    k.kids.push(a.take())',
             'k = Nd()', 'o = Nd()'),
    'closure': (f'var k: func() -> Int = {FUNC}\nvar o: func() -> Int = {FUNC}', CAPTURE % 'k', f'k = {FUNC}', f'o = {FUNC}'),
    'closures': (f'var k: func() -> Int = {FUNC}\nvar o: func() -> Int = {FUNC}', CAPTURE % 'k' + '\n    o = k',
                 f'k = {FUNC}\n    o = {FUNC}', f'k = {FUNC}'),
    'closurehandle': (f'var k: func() -> Int = {FUNC}\nvar o: func() -> Int = {FUNC}',
                      'val g = shared Bx(1)\n    g.r = rs.remove(0)\n    k = func() -> Int { return g.r.xs[0].c.id }',
                      f'k = {FUNC}', f'o = {FUNC}'),
    'closurefield': ('object Bt {\n    var f: func() -> Int\n    init() { self.f = %s }\n}\nvar k: Bt = Bt()\nvar o: Bt = Bt()' % FUNC,
                     CAPTURE % 'k.f', 'k = Bt()', 'o = Bt()'),
    # a field that an init stores again: only the first store ends nothing
    'initagain': ('var k: [R] = []\nobject In {\n    var r: R\n    init(b: Bool) {\n        self.r = R(5)\n'
                  '        if b { self.r = k.remove(0) }\n        self.r = R(99)\n    }\n}', 'k.push(rs.remove(0))',
                  'val n = In(true)\n    println("{n.r.xs.len()}")', 'val n = In(false)\n    println("{n.r.xs.len()}")'),
    'initmaybe': ('var k: [R] = []\nobject In {\n    var r: R\n    init(b: Bool) {\n'
                  '        if b { self.r = k.remove(0) }\n        self.r = R(99)\n    }\n}', 'k.push(rs.remove(0))',
                  'val n = In(true)\n    println("{n.r.xs.len()}")', 'val n = In(false)\n    println("{n.r.xs.len()}")'),
    'initlist': ('var k: [R] = []\nobject In {\n    var l: [R]\n    init(b: Bool) {\n'
                 '        if b { self.l = [k.remove(0)] }\n        self.l = [R(99)]\n    }\n}', 'k.push(rs.remove(0))',
                 'val n = In(true)\n    println("{n.l.len()}")', 'val n = In(false)\n    println("{n.l.len()}")'),
    'initelem': ('var k: [R] = []\nobject In {\n    var l: [R; 2]\n    init() {\n'
                 '        self.l = [k.remove(0), R(5)]\n        self.l[0] = R(99)\n    }\n}', 'k.push(R(7))\n    k.push(rs.remove(0))',
                 'k.remove(0)\n    val n = In()\n    println("{n.l.len()}")', 'val n = In()\n    println("{n.l.len()}")'),
    # an owner with a `drop` block, which must not have run when the program stops
    'dropvar': (OW + 'var k: Ow = Ow(1)\nvar o: Ow = Ow(2)', 'k.l[0] = rs.remove(0)', 'k = Ow(99)', 'o = Ow(98)'),
    'dropelem': (OW + 'var k: [Ow] = [Ow(1), Ow(2)]', 'k[0].l[0] = rs.remove(0)', 'k[0] = Ow(99)', 'k[1] = Ow(98)'),
    'dropfield': (OW + 'object F {\n    var w: Ow\n    init() { self.w = Ow(3) }\n}\nvar k: F = F()\nvar o: F = F()',
                  'k.w.l[0] = rs.remove(0)', 'k.w = Ow(99)', 'o.w = Ow(98)'),
    'dropmap': (OW + 'var k: Map[Int, Ow] = Map[Int, Ow]()',
                'var w = Ow(1)\n    w.l[0] = rs.remove(0)\n    k.put(1, w.take())\n    k.put(2, Ow(2))', 'k.put(1, Ow(99))',
                'k.put(2, Ow(98))'),
    'dropopt': (OW + 'var k: Ow? = null\nvar o: Ow? = Ow(3)', 'var w = Ow(1)\n    w.l[0] = rs.remove(0)\n    k = w.take()',
                'k = null', 'o = null'),
    'drophandle': (OW + 'var k: shared Ow = shared Ow(1)\nvar o: shared Ow = shared Ow(2)', 'k.l[0] = rs.remove(0)',
                   'k = shared Ow(99)', 'o = shared Ow(98)'),
}
TAKE = 'rs[0].xs.remove(0)'
ROW = 'object Rw {\n    val a: Int\n    val n: Named\n}\n'
IFACES = {
    'iface': ('var k: Named = H(1)\nvar o: Named = H(2)', f'k = {TAKE}', 'k = H(99)', 'o = H(99)'),
    'ifaceother': ('var k: Named = H(1)\nvar o: Named = H(2)', f'k = {TAKE}', 'k = S(99)', 'o = S(99)'),
    'ifacevar': ('var k: Named = H(1)\nvar o: Named = H(2)\nfunc set(var n: Named) { n = H(99) }', f'k = {TAKE}', 'set(k)', 'set(o)'),
    'ifaceconcrete': ('var k: H = H(1)\nvar o: H = H(2)\nfunc set(var n: Named) { n = H(99) }', f'k = {TAKE}', 'set(k)', 'set(o)'),
    'ifacecolumn': ('var k: [H, layout: soa] = [H(1), H(2)]\nfunc set(var n: Named) { n = H(99) }', f'k[0] = {TAKE}', 'set(k[0])',
                    'set(k[1])'),
    'ifacefield': ('object F {\n    var n: Named\n    init(i: Int) { self.n = H(i) }\n}\nvar k: F = F(1)\nvar o: F = F(2)',
                   f'k.n = {TAKE}', 'k.n = S(99)', 'o.n = S(99)'),
    'ifaceholder': ('object F {\n    var n: Named\n    init(i: Int) { self.n = H(i) }\n}\nvar k: F = F(1)\nvar o: F = F(2)',
                    f'k.n = {TAKE}', 'k = F(99)', 'o = F(99)'),
    'ifaceinit': ('var k: [H] = []\nobject In {\n    var n: Named\n    init(b: Bool) {\n'
                  '        if b { self.n = k.remove(0) }\n        self.n = H(99)\n    }\n}', f'k.push({TAKE})',
                  'val n = In(true)\n    println("{n.n.nm()}")', 'val n = In(false)\n    println("{n.n.nm()}")'),
    'ifaceopt': ('var k: Named? = null\nvar o: Named? = H(2)', f'k = {TAKE}', 'k = null', 'o = null'),
    'ifacelist': ('var k: [Named] = [H(1), S(1), H(2)]', f'k[0] = {TAKE}', 'k[0] = H(99)', 'k[2] = H(99)'),
    'ifacelistother': ('var k: [Named] = [H(1), S(1), H(2)]', f'k[0] = {TAKE}', 'k[0] = S(99)', 'k[2] = S(99)'),
    'ifacelistpush': ('var k: [Named] = [H(1), S(1)]', f'k.push({TAKE})', 'k[2] = H(99)', 'k[0] = H(99)'),
    'ifacelistvar': ('var k: [Named] = [H(1), S(1), H(2)]\nfunc set(var n: Named) { n = H(99) }', f'k[0] = {TAKE}', 'set(k[0])',
                     'set(k[2])'),
    'ifacelistwhole': ('var k: [Named] = [S(1)]\nvar o: [Named] = [H(1), S(2)]', f'k.push({TAKE})', 'k = [S(99)]', 'o = [S(99)]'),
    'ifacefixed': ('var k: [Named; 2] = [H(1), S(2)]', f'k[0] = {TAKE}', 'k[0] = S(99)', 'k[1] = H(99)'),
    'ifacesome': ('var k: [Named; <= 3] = [H(1), S(2)]\nvar o: [Named; <= 3] = [H(1)]', f'k[0] = {TAKE}', 'k.clear()', 'o.clear()'),
    'ifacemap': ('var k: Map[Int, Named] = Map[Int, Named]()', f'k.put(1, {TAKE})\n    k.put(2, H(2))', 'k.put(1, S(99))',
                 'k.put(2, S(99))'),
    # (the row is gathered from its columns before it is asked)
    'ifacerow': (ROW + 'var k: [Rw, layout: soa] = [Rw(1, S(1)), Rw(2, S(2))]', f'k.push(Rw(3, {TAKE}))',
                 'k[2] = Rw(9, S(99))', 'k[1] = Rw(9, S(99))'),
    'ifacerows': (ROW + 'var k: [Rw, layout: soa] = [Rw(1, S(1)), Rw(2, S(2))]', f'k.push(Rw(3, {TAKE}))',
                  'k = [Rw(9, S(99))]', 'k[1] = Rw(9, S(99))'),
    'ifacebox': ('var k: Box[Named] = Box(S(1))\nvar o: Box[Named] = Box(H(1))', f'k = Box({TAKE})', 'k = Box(S(99))',
                 'o = Box(S(99))'),
}
TARGETS = {'own': 'stop', 'other': 'ok', 'none': 'ok'}
STOP = 'an object that is in use was changed'


def program(holder, kind):
    decls, move, own, other = (HOLDERS.get(holder) or IFACES[holder])
    text, large = kind == 'text', kind == 'large'
    pads = range(20) if large else ()
    head = HEAD % {
        'field': '    var name: String\n' if text else '',
        'set': '        self.name = "connection number {i} long enough for the heap"\n' if text else '',
        'pad': ''.join(f'    var a{i}: Int\n' for i in pads),
        'padset': ''.join(f'        self.a{i} = {i}\n' for i in pads),
    }
    return head + decls + '\n' + TAIL % {'move': move, 'own': own, 'other': other}


def run_one(ironc, work, holder, kind, valgrind):
    """[(name, right, note)] of one program, for each target."""
    name = f'{holder}_{kind}'
    src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(program(holder, kind))
    b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600)
    if b.returncode != 0:
        return [(name, False, 'does not build: ' + (b.stderr + b.stdout)[:600])]
    out = []
    for target, want in TARGETS.items():
        cmd = [exe, target]
        if valgrind:
            cmd = ['valgrind', '-q', '--error-exitcode=97', '--leak-check=no'] + cmd
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, cwd=work)
        if valgrind and (r.returncode == 97 or 'Invalid read' in r.stderr or 'uninitialised' in r.stderr):
            got, note = 'memory error', r.stderr[:600]
        elif STOP in r.stderr:
            got, note = ('dropped, then stop' if 'dropped' in r.stdout else 'stop'), ''
        elif r.returncode == 0 and 'read 10\n' in r.stdout and 'end\n' in r.stdout:
            got, note = 'ok', ''
        else:
            got, note = 'other', (r.stdout + r.stderr)[:400]
        out.append((f'{name}_{target}', got == want, f'expected {want}, got {got} {note}'))
    os.remove(exe)
    return out


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 4
    stride = int(args[args.index('--stride') + 1]) if '--stride' in args else 1
    only = args[args.index('--only') + 1] if '--only' in args else ''
    valgrind = '--valgrind' in args
    cases = [*itertools.product(HOLDERS, ('text', 'number')), *itertools.product(IFACES, ('text', 'number', 'large'))]
    cases = [c for c in cases[::stride] if only in '_'.join(c)]
    if '--list' in args:
        print('\n'.join('_'.join(c) for c in cases))
        return 0
    if valgrind and not shutil.which('valgrind'):
        print('for_round_lent_replaced_owner_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    cells = []
    with ThreadPoolExecutor(jobs) as ex:
        for got in ex.map(lambda c: run_one(ironc, work, c[0], c[1], valgrind), cases):
            cells += got
    failed = [c for c in cells if not c[1]]
    for name, _, note in failed[:400]:
        print(f'FAIL {name}: {note}')
    print(f'{len(cases)} programs, {len(cells)} runs, {len(failed)} failures')
    if failed or not cells:
        print('for_round_lent_replaced_owner_matrix FAILED')
        return 1
    print('for_round_lent_replaced_owner_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
