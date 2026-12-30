#!/usr/bin/env python3
"""An object put in a lock and then used by its own name (#3866).

A lock orders the threads that take it. A function that makes an object, puts
it in a lock and goes on using it by the name it made it under takes no lock
for that use, and another thread may have the object from the lock by then.
Each program calls such a function beside a task that uses what is in the lock:

  reject   the race, by how the object gets into the lock, what the name is,
           and how the caller comes to call the function. ThreadSanitizer
           reports all but `left_task`, `two_guard` and `set_list` within
           twelve runs: there the two threads seldom meet (--tsan);
  accept   correct: the name is used before the object is put there, or while
           the guard is held, or is of another object, or no other thread
           takes that lock;
  over     correct, and refused for another reason: the caller hands an
           object of that type to the function by name, two locks of a type
           that one name does not tell apart, or a list of such objects. The
           cells of `one_container` are this rule's own (#3891).

The options and the runner are those of inner_lock_matrix.py.
"""
import sys

import inner_lock_matrix as runner

# Most loops take a lock of their own on every turn: the C compiler then keeps
# the access in the loop, and the threads overlap.
HEAD = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
}
object Bx {
    val m: Mutex[shared Cell]
}
object Ls {
    val m: Mutex[[shared Cell]]
}
object Nd {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
}
object Nl {
    var kids: [shared Cell]
    init(c: shared Cell) { self.kids = [c] }
    func up() { for k in self.kids { k.v += 1 } }
}
object Bl {
    val m: Mutex[shared Nl]
}
object Bn {
    val m: Mutex[shared Nd]
}
object Rw {
    val m: RWLock[shared Cell]
}
func bump(c: shared Cell) {
    val own = Mutex(0)
    for i in range(20000) {
        own.lock().set(i)
        c.v += 1
    }
}
func rd(c: shared Cell) -> Int {
    val own = Mutex(0)
    var s = 0
    for i in range(20000) {
        own.lock().set(i)
        s += c.v
    }
    return s
}
func see(b: shared Bx) {
    for i in range(200) {
        val g = b.m.lock()
        for k in range(200) { g.get().v += 1 }
    }
}
func sel(b: shared Ls) {
    var s = 0
    for i in range(200) {
        val g = b.m.lock()
        for k in range(200) { s += g.get()[0].v }
    }
}
func sbl(b: shared Bl) {
    for i in range(200) {
        val g = b.m.lock()
        for k in range(200) {
            g.get().up()
        }
    }
}
func sen(b: shared Bn) {
    for i in range(200) {
        val g = b.m.lock()
        for k in range(200) { g.get().c.v += 1 }
    }
}
func serw(b: shared Rw) {
    for i in range(200) {
        val g = b.m.write()
        for k in range(200) { g.get().v += 1 }
    }
}
'''
REJECT, ACCEPT, OVER = {}, {}, {}


def P(into, name, decls, put='put(b)', see='see(b)', mk='val b = shared Bx(Mutex(shared Cell(0)))', reps=20, main=None):
    """`put` runs in a task and `see` beside it, `reps` times each."""
    assert name not in into, name
    into[name] = HEAD + decls + (main or '''func main() {
    %s
    val t = spawn("t") {
        for r in range(%d) { %s }
        return 1
    }
    for r in range(%d) { %s }
    println("{await t}")
}
''' % (mk, reps, put, reps, see))


def F(body, sig='b: shared Bx', pre=''):
    """The function that puts the object in the lock, after `pre`."""
    return pre + 'func put(%s) {\n' % sig + ''.join('    ' + line + '\n' for line in body.split('\n')) + '}\n'


C = 'val c = shared Cell(0)\n'
S = 'b.m.lock().set(c)\n'
# What is in the lock: a list, an object that has a list, one that has a field.
LS = dict(see='sel(b)', mk='val b = shared Ls(Mutex([shared Cell(0)]))')
BL = dict(see='sbl(b)', mk='val b = shared Bl(Mutex(shared Nl(shared Cell(0))))')
BN = dict(see='sen(b)', mk='val b = shared Bn(Mutex(shared Nd(shared Cell(0))))')
RW = dict(see='serw(b)', mk='val b = shared Rw(RWLock(shared Cell(0)))')
# A lock that is a global.
GL = dict(mk='val b = 0', see='seeg()')
GG = '''val G = Mutex(shared Cell(0))
func seeg() {
    for i in range(200) {
        val g = G.lock()
        for k in range(200) { g.get().v += 1 }
    }
}
'''
ST = 'func store(b: shared Bx, c: shared Cell) { b.m.lock().set(c) }\n'


def races():
    P(REJECT, 'callee', F(C + S + 'bump(c)'))
    P(REJECT, 'field', F(C + S + 'for i in range(20000) { c.v += 1 }'))
    P(REJECT, 'read', F(C + S + 'println("{rd(c)}")'))
    P(REJECT, 'task_body', F('return'), put=C.strip() + '\n            ' + S.strip() + '\n            bump(c)\n       ')
    P(REJECT, 'main_body', F('return'), put='see(b)', see=C.strip() + '\n        ' + S.strip() + '\n        bump(c)\n   ')
    P(REJECT, 'param_fresh', F(S + 'bump(c)', 'b: shared Bx, c: shared Cell'), put='put(b, shared Cell(0))')
    P(REJECT, 'param_named', F(S + 'bump(c)', 'b: shared Bx, c: shared Cell'), put='val c = shared Cell(0)\n            put(b, c)')
    P(REJECT, 'store_callee', F(C + 'store(b, c)\nbump(c)', pre=ST))
    P(REJECT, 'store_callee_body', ST, put='val c = shared Cell(0)\n            store(b, c)\n            bump(c)')
    P(REJECT, 'store_deep', F(C + 'store2(b, c)\nbump(c)', pre=ST + 'func store2(b: shared Bx, c: shared Cell) { store(b, c) }\n'))
    P(REJECT, 'put_deep', F(C + S + 'bump(c)') + 'func outer(b: shared Bx) { put(b) }\n', put='outer(b)')
    P(REJECT, 'global', GG + '''func put(b: Int) {
    val c = shared Cell(0)
    G.lock().set(c)
    bump(c)
}
''', **GL)
    P(REJECT, 'alias_before', F(C + 'val d = c\n' + S + 'bump(d)'))
    P(REJECT, 'alias_after', F(C + S + 'val d = c\nbump(d)'))
    P(REJECT, 'wrapper', F(C + 'val n = Nd(c)\n' + S + 'bump(n.c)'))
    P(REJECT, 'list_local', F(C + 'val xs = [c]\n' + S + 'bump(xs[0])'))
    P(REJECT, 'list_loop', F(C + 'val xs = [c]\n' + S + 'for x in xs { bump(x) }'))
    P(REJECT, 'push_local', F(C + 'var xs: [shared Cell] = []\nxs.push(c)\n' + S + 'bump(xs[0])'))
    P(REJECT, 'push', F(C + 'b.m.lock().get().kids.push(c)\nbump(c)', 'b: shared Bl'), **BL)
    P(REJECT, 'set_list', F(C + 'b.m.lock().set([c])\nbump(c)', 'b: shared Ls'), **LS)
    P(REJECT, 'assign', F(C + 'b.m.lock().get().c = c\nbump(c)', 'b: shared Bn'), **BN)
    P(REJECT, 'set_node', F(C + 'b.m.lock().set(shared Nd(c))\nbump(c)', 'b: shared Bn'), **BN)
    P(REJECT, 'set_node_named', F(C + 'val n = shared Nd(c)\nb.m.lock().set(n)\nbump(c)', 'b: shared Bn'), **BN)
    P(REJECT, 'set_node_through', F('val n = shared Nd(shared Cell(0))\nb.m.lock().set(n)\nbump(n.c)', 'b: shared Bn'), **BN)
    P(REJECT, 'rw', F(C + 'b.m.write().set(c)\nbump(c)', 'b: shared Rw'), **RW)
    P(REJECT, 'guard_scope', F(C + 'if true {\n    val g = b.m.lock()\n    g.set(c)\n}\nbump(c)'))
    P(REJECT, 'result', '''func put(b: shared Bx) -> shared Cell {
    val c = shared Cell(0)
    b.m.lock().set(c)
    return c
}
func use(b: shared Bx) {
    val c = put(b)
    bump(c)
}
''', put='use(b)')
    P(REJECT, 'result_direct', '''func put(b: shared Bx) -> shared Cell {
    val c = shared Cell(0)
    b.m.lock().set(c)
    return c
}
func use(b: shared Bx) { bump(put(b)) }
''', put='use(b)')
    P(REJECT, 'result_node', '''func put(b: shared Bx) -> Nd {
    val c = shared Cell(0)
    b.m.lock().set(c)
    return Nd(c)
}
func use(b: shared Bx) {
    val c = put(b)
    bump(c.c)
}
''', put='use(b)')
    P(REJECT, 'method', F('return') + '''object Sv {
    val m: Mutex[shared Cell]
    func put() {
        val c = shared Cell(0)
        self.m.lock().set(c)
        bump(c)
    }
    readonly func see() {
        for i in range(200) {
            val g = self.m.lock()
            for k in range(200) { g.get().v += 1 }
        }
    }
}
''', mk='val b = shared Sv(Mutex(shared Cell(0)))', put='b.put()', see='b.see()')
    P(REJECT, 'mutex_param', F(C + 'm.lock().set(c)\nbump(c)', 'm: shared Mutex[shared Cell]') + 'func sm(m: shared Mutex[shared Cell]) { for i in range(20000) { m.lock().get().v += 1 } }\n', mk='val b = shared Mutex(shared Cell(0))', see='sm(b)')
    P(REJECT, 'loop_next', F('val c = shared Cell(0)\nfor i in range(3) {\n    bump(c)\n    b.m.lock().set(c)\n}'))
    P(REJECT, 'branch', F(C + 'if c.v == 0 { b.m.lock().set(c) }\nbump(c)'))
    P(REJECT, 'defer', F(C + 'defer bump(c)\n' + S))
    P(REJECT, 'lambda', F('return'), put='f()', mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val f = func() {\n        val c = shared Cell(0)\n        b.m.lock().set(c)\n        bump(c)\n    }')
    P(REJECT, 'lambda_callee', F(C + S + 'bump(c)'), put='f()', mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val f = func() { put(b) }')
    P(REJECT, 'lambda_given', F(C + S + 'bump(c)') + 'func run(f: func() -> Void) { f() }\n', put='run(func() { put(b) })')
    P(REJECT, 'lambda_uses', F(C + 'val f = func() { bump(c) }\n' + S + 'f()'))
    P(REJECT, 'iface', F('return') + '''interface Pt { func put(b: shared Bx) }
object Pa impl Pt {
    val n: Int
    func put(b: shared Bx) {
        val c = shared Cell(0)
        b.m.lock().set(c)
        bump(c)
    }
}
func go(var p: Pt, b: shared Bx) { p.put(b) }
''', put='var p = Pa(1)\n            go(p, b)')
    P(REJECT, 'left_task', F(C + S + 'spawn("u") { bump(c) }'), reps=4)
    P(REJECT, 'left_task_awaited', F(C + S + 'val u = spawn("u") {\n    bump(c)\n    return 1\n}\nval k = await u'), reps=4)
    P(REJECT, 'drop_block', F('return') + '''object Dr {
    val b: shared Bx
    drop {
        val c = shared Cell(0)
        self.b.m.lock().set(c)
        bump(c)
    }
}
func end(b: shared Bx) { val d = Dr(b) }
''', put='end(b)')
    P(REJECT, 'drop_after', F('val d = Dq(shared Cell(0))\nb.m.lock().set(d.c)', pre='''object Dq {
    val c: shared Cell
    drop { bump(self.c) }
}
'''))
    P(REJECT, 'field_held', F('b.m.lock().set(p.c)\nbump(p.c)', 'b: shared Bx, p: Nd'), put='put(b, Nd(shared Cell(0)))')
    P(REJECT, 'out_param', '''func put(b: shared Bx, var out: [shared Cell]) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    out.push(c)
}
func use(b: shared Bx) {
    var out: [shared Cell] = []
    put(b, out)
    bump(out[0])
}
''', put='use(b)')
    P(REJECT, 'new_lock_global', '''var Q = 0
object Rl {
    var xs: [shared Bx]
    init() { self.xs = [] }
    func up() { for x in self.xs { x.m.lock().get().v += 1 } }
}
object Reg {
    val m: Mutex[shared Rl]
}
func put(r: shared Reg) {
    val c = shared Cell(0)
    val x = shared Bx(Mutex(c))
    r.m.lock().get().xs.push(x)
    bump(c)
}
func sr(r: shared Reg) {
    for i in range(200) {
        val g = r.m.lock()
        for k in range(200) { g.get().up() }
    }
}
''', mk='val b = shared Reg(Mutex(shared Rl()))', see='sr(b)')
    P(REJECT, 'typed_none', '''object Bo {
    val m: Mutex[shared Cell?]
}
func put(b: shared Bo) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    bump(c)
}
func so(b: shared Bo) {
    for i in range(20000) {
        val g = b.m.lock()
        val x = g.get()
        if x != null { x.v += 1 }
    }
}
''', mk='val b = shared Bo(Mutex[shared Cell?](null))', see='so(b)')
    P(REJECT, 'weak', F(C + 'val w = c.weak()\n' + S + 'val d = w.shared()\nif d != null { bump(d) }'))
    P(REJECT, 'two_guard', F(C + 'val g = b.m.lock()\ng.set(c)\nval h = o.m.lock()\nh.set(c)\nbump(c)', 'b: shared Bx, o: shared Bx'), mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val o = shared Bx(Mutex(shared Cell(0)))', put='put(b, o)', see='see(o)')
    P(REJECT, 'generic', '''func putg[T](m: shared Mutex[T], v: T) { m.lock().set(v) }
func put(b: shared Mutex[shared Cell]) {
    val c = shared Cell(0)
    putg(b, c)
    bump(c)
}
func sm(m: shared Mutex[shared Cell]) { for i in range(20000) { m.lock().get().v += 1 } }
''', mk='val b = shared Mutex(shared Cell(0))', see='sm(b)')
    P(REJECT, 'match_bound', F(C + 'val e = En.A(c)\n' + S + 'match e {\n    En.A(x) -> { bump(x) }\n    En.B -> {}\n}', pre='enum En { A(shared Cell), B }\n'))
    P(REJECT, 'tuple', F('val (c, n) = (shared Cell(0), 1)\n' + S + 'bump(c)'))
    P(REJECT, 'from_call', F('val c = mk()\n' + S + 'bump(c)', pre='func mk() -> shared Cell { return shared Cell(0) }\n'))
    P(REJECT, 'fresh_factory', GG + '''func put() -> shared Cell {
    val c = shared Cell(0)
    G.lock().set(c)
    return c
}
''', mk='val b = 0', see='seeg()', put='bump(put())')
    P(REJECT, 'fresh_factory_named', GG + '''func put() -> shared Cell {
    val c = shared Cell(0)
    G.lock().set(c)
    return c
}
''', mk='val b = 0', see='seeg()', put='val c = put()\n            bump(c)')
    P(REJECT, 'init_global', GG + '''object Kp {
    val c: shared Cell
    init() {
        val c = shared Cell(0)
        G.lock().set(c)
        self.c = c
    }
}
''', mk='val b = 0', see='seeg()', put='val x = Kp()\n            bump(x.c)')
    P(REJECT, 'init_global_callee', GG + '''object Kp {
    val c: shared Cell
    init() {
        val c = shared Cell(0)
        G.lock().set(c)
        self.c = c
    }
}
func put() {
    val x = Kp()
    bump(x.c)
}
''', mk='val b = 0', see='seeg()', put='put()')
    P(REJECT, 'init_uses', GG + '''object Kp {
    val n: Int
    init() {
        val c = shared Cell(0)
        G.lock().set(c)
        bump(c)
        self.n = 1
    }
}
''', mk='val b = 0', see='seeg()', put='val x = Kp()')
    P(REJECT, 'self_field', '''object Sv {
    val m: Mutex[shared Cell]
    var c: shared Cell
    init() {
        self.m = Mutex(shared Cell(0))
        self.c = shared Cell(0)
    }
    func put() {
        self.m.lock().set(self.c)
        bump(self.c)
    }
    func see() { for i in range(20000) { self.m.lock().get().v += 1 } }
}
''', mk='val b = shared Sv()', put='b.put()', see='b.see()')
    P(REJECT, 'weak_lock', F('return') + '''func putw(w: weak Bx) {
    val b = w.shared()
    if b != null {
        val c = shared Cell(0)
        b.m.lock().set(c)
        bump(c)
    }
}
''', put='putw(b.weak())')
    P(REJECT, 'list_of_locks', '''func puts(xs: [shared Bx]) {
    val c = shared Cell(0)
    xs[0].m.lock().set(c)
    bump(c)
}
''', mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val xs = [b]', put='puts(xs)')
    P(REJECT, 'func_param', '''func with(b: shared Bx, f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    f(c)
}
''', put='with(b, func(x: shared Cell) { bump(x) })')
    P(REJECT, 'func_param_stores', '''func with(f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    f(c)
    bump(c)
}
''', put='with(func(x: shared Cell) { b.m.lock().set(x) })')
    P(REJECT, 'lambda_store_inner', F('val st = func(x: shared Cell) { b.m.lock().set(x) }\n' + C + 'st(c)\nbump(c)'))
    P(REJECT, 'lambda_capture_store', F(C + 'val st = func() { b.m.lock().set(c) }\nst()\nbump(c)'))
    P(REJECT, 'recursive', '''func put(b: shared Bx, n: Int, c: shared Cell) {
    if n == 0 { b.m.lock().set(c) } else { put(b, n - 1, c) }
}
func use(b: shared Bx) {
    val c = shared Cell(0)
    put(b, 3, c)
    bump(c)
}
''', put='use(b)')
    P(REJECT, 'recursive_result', '''func put(b: shared Bx, n: Int) -> shared Cell {
    if n > 0 { return put(b, n - 1) }
    val c = shared Cell(0)
    b.m.lock().set(c)
    return c
}
func use(b: shared Bx) {
    val c = put(b, 2)
    bump(c)
}
''', put='use(b)')
    P(REJECT, 'guard_param', '''func fillg(g: MutexGuard[shared Cell], c: shared Cell) { g.set(c) }
func put(b: shared Bx) {
    val c = shared Cell(0)
    if true {
        val g = b.m.lock()
        fillg(g, c)
    }
    bump(c)
}
''', put='put(b)')
    P(REJECT, 'guard_param_result', '''func fillg(g: MutexGuard[shared Cell]) -> shared Cell {
    val c = shared Cell(0)
    g.set(c)
    return c
}
func put(b: shared Bx) {
    val c = fillg(b.m.lock())
    bump(c)
}
''')
    P(REJECT, 'map_local', F(C + 'var m = Map[Int, shared Cell]()\nm.put(1, c)\n' + S + 'val x = m.get(1)\nif x != null { bump(x) }'))
    P(REJECT, 'opt_local', F('var c: shared Cell? = null\nc = shared Cell(0)\nif c != null {\n    b.m.lock().set(c)\n    bump(c)\n}'))
    P(REJECT, 'taken_from_param', F('val c = xs[0]\n' + S + 'bump(c)', 'b: shared Bx, xs: [shared Cell]'), put='put(b, [shared Cell(0)])')
    P(REJECT, 'global_open', GG.replace('G', 'H') + '''var Q = 0
func put(b: Int) {
    val c = shared Cell(0)
    H.lock().set(c)
    val d = c
    bump(d)
}
''', mk='val b = 0', see='seeg()'.replace('seeg', 'seeg'))
    P(REJECT, 'method_set_held', '''object Hd {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
    func link(c: shared Cell) { self.c = c }
    func up() { self.c.v += 1 }
}
object Bh {
    val m: Mutex[shared Hd]
}
func put(b: shared Bh) {
    val c = shared Cell(0)
    b.m.lock().get().link(c)
    bump(c)
}
func sh(b: shared Bh) { for i in range(20000) { b.m.lock().get().up() } }
''', mk='val b = shared Bh(Mutex(shared Hd()))', see='sh(b)')
    P(REJECT, 'value_in_lock', '''object Vd {
    val c: shared Cell
    val n: Int
}
object Bv {
    val m: Mutex[Vd]
}
func put(b: shared Bv) {
    val c = shared Cell(0)
    b.m.lock().set(Vd(c, 1))
    bump(c)
}
func sv(b: shared Bv) { for i in range(20000) { b.m.lock().get().c.v += 1 } }
''', mk='val b = shared Bv(Mutex(Vd(shared Cell(0), 1)))', see='sv(b)')
    P(REJECT, 'iface_value', '''interface Up { func up() }
object Ua impl Up {
    val c: shared Cell
    func up() { self.c.v += 1 }
}
object Bu {
    val m: Mutex[shared Up]
}
func mku(c: shared Cell) -> shared Up {
    val x: Up = Ua(c)
    return shared x.take()
}
func put(b: shared Bu) {
    val c = shared Cell(0)
    b.m.lock().set(mku(c))
    bump(c)
}
func su(b: shared Bu) { for i in range(20000) { b.m.lock().get().up() } }
''', mk='val b = shared Bu(Mutex(mku(shared Cell(0))))', see='su(b)')
    P(REJECT, 'nested_drop', F(C + S + 'bump(c)') + '''object Dr {
    val b: shared Bx
    drop { put(self.b) }
}
func end(b: shared Bx) { val d = Dr(b) }
''', put='end(b)')
    P(REJECT, 'global_fn', GG + '''val F: threadsafe func() -> Void = func() {
    val c = shared Cell(0)
    G.lock().set(c)
    bump(c)
}
''', mk='val b = 0', see='seeg()', put='F()')
    P(REJECT, 'fn_value', F(C + S + 'bump(c)'), put='pf(b)', mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val pf = put')
    P(REJECT, 'fn_field', F(C + S + 'bump(c)') + 'object Hf { val f: threadsafe func(shared Bx) -> Void }\nfunc run(h: Hf, b: shared Bx) { h.f(b) }\n', put='run(Hf(put), b)')
    P(REJECT, 'fn_list', F(C + S + 'bump(c)') + 'func run(fs: [threadsafe func(shared Bx) -> Void], b: shared Bx) { for f in fs { f(b) } }\n', put='run([put], b)')
    P(REJECT, 'func_param_named', '''func with(b: shared Bx, f: func(shared Bx, shared Cell) -> Void) {
    val c = shared Cell(0)
    f(b, c)
    bump(c)
}
func st(b: shared Bx, c: shared Cell) { b.m.lock().set(c) }
''', put='with(b, st)')
    P(REJECT, 'func_param_forward', '''func with(f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    f(c)
    bump(c)
}
func with2(f: func(shared Cell) -> Void) { with(f) }
''', put='with2(func(x: shared Cell) { b.m.lock().set(x) })')
    P(REJECT, 'func_param_result', '''func with(f: func() -> shared Cell) {
    val c = f()
    bump(c)
}
''', put='with(func() -> shared Cell {\n                val x = shared Cell(0)\n                b.m.lock().set(x)\n                return x\n            })')
    P(REJECT, 'parallel_mixed', F(C + S + 'bump(c)'), main='''func main() {
    val b = shared Bx(Mutex(shared Cell(0)))
    for i in range(8) parallel { if i % 2 == 0 { put(b) } else { see(b) } }
}
''')
    P(REJECT, 'put_and_take', F(C + S + 'bump(c)\nsee(b)'), see='put(b)')
    P(REJECT, 'stored_by_other', F(C + S + 'bump(c)') + '''func swap(b: shared Bx) {
    val g = b.m.lock()
    g.get().v += 1
    g.set(shared Cell(0))
}
''', see='for q in range(20000) { swap(b) }', reps=3)


def correct():
    P(ACCEPT, 'two_tasks', F(C + S + 'bump(c)'), see='put(b)')
    P(ACCEPT, 'before', F(C + 'bump(c)\n' + S))
    P(ACCEPT, 'loop_new', F('for i in range(3) {\n    val c = shared Cell(i)\n    bump(c)\n    b.m.lock().set(c)\n}'))
    P(ACCEPT, 'var_new', F('var c = shared Cell(0)\nfor i in range(3) {\n    bump(c)\n    b.m.lock().set(c)\n    c = shared Cell(i)\n}'))
    P(ACCEPT, 'while_held', F(C + 'val g = b.m.lock()\ng.set(c)\nbump(c)'))
    P(ACCEPT, 'held_again', F(C + 'if true {\n    val g = b.m.lock()\n    g.set(c)\n}\nval h = b.m.lock()\nbump(c)'))
    P(ACCEPT, 'other_object', F(C + 'val d = shared Cell(1)\n' + S + 'bump(d)'))
    P(ACCEPT, 'other_later', F(C + S + 'val d = shared Cell(1)\nbump(d)\nb.m.lock().set(d)'))
    P(ACCEPT, 'through_lock', F(C + S + 'see(b)'))
    P(ACCEPT, 'only_store', F(C + S))
    P(ACCEPT, 'store_callee', F(C + 'bump(c)\nstore(b, c)', pre=ST))
    P(ACCEPT, 'number', F(C + 'c.v = 5\nb.m.lock().set(shared Cell(c.v))\nbump(c)'))
    P(ACCEPT, 'private_lock', F(C + 'val m = Mutex(c)\nm.lock().get().v += 1\nbump(c)'))
    P(ACCEPT, 'private_task', F(C + 'val m = shared Mutex(c)\nval u = spawn("u") {\n    for i in range(100) { m.lock().get().v += 1 }\n    return 1\n}\nval k = await u\nbump(c)'), reps=4)
    P(ACCEPT, 'made_then_out', '''func put(b: shared Bx) -> shared Bx {
    val c = shared Cell(0)
    val x = shared Bx(Mutex(c))
    bump(c)
    return x
}
''', put='val x = put(b)')
    P(ACCEPT, 'serial', F(C + S + 'bump(c)'), main='''func main() {
    val b = shared Bx(Mutex(shared Cell(0)))
    put(b)
    see(b)
    val t = spawn("t") {
        see(b)
        return 1
    }
    println("{await t}")
    put(b)
}
''')
    P(ACCEPT, 'returns', '''func put(b: shared Bx) -> Int {
    val c = shared Cell(0)
    bump(c)
    val n = c.v
    b.m.lock().set(c)
    return n
}
''', put='val n = put(b)')
    P(ACCEPT, 'branch_return', F(C + 'if c.v == 0 {\n    b.m.lock().set(c)\n    return\n}\nbump(c)'))
    P(ACCEPT, 'other_type', F(C + S + 'val n = shared Ot(0)\nn.w += 1', pre='''object Ot {
    var w: Int
    init(w: Int) { self.w = w }
}
'''))
    P(ACCEPT, 'parallel', F(C + S + 'bump(c)'), main='''func main() {
    val b = shared Bx(Mutex(shared Cell(0)))
    for i in range(4) parallel { put(b) }
}
''')
    P(ACCEPT, 'factory_param', '''func with(b: shared Bx, f: func() -> shared Cell) {
    val c = f()
    bump(c)
    b.m.lock().set(c)
}
''', put='with(b, func() -> shared Cell { return shared Cell(0) })')
    P(ACCEPT, 'guard_param', '''func fillg(g: MutexGuard[shared Cell]) {
    val c = shared Cell(0)
    g.set(c)
    bump(c)
}
func put(b: shared Bx) { fillg(b.m.lock()) }
''')
    P(ACCEPT, 'guard_param_scope', '''func fillg(g: MutexGuard[shared Cell], c: shared Cell) { g.set(c) }
func put(b: shared Bx) {
    val c = shared Cell(0)
    val g = b.m.lock()
    fillg(g, c)
    bump(c)
}
''')
    P(ACCEPT, 'rw_held', F(C + 'val g = b.m.write()\ng.set(c)\nbump(c)', 'b: shared Rw'), **RW)
    P(ACCEPT, 'loop_held', F(C + 'for i in range(3) {\n    val g = b.m.lock()\n    g.set(c)\n    bump(c)\n}'))
    P(ACCEPT, 'copy_first', F('val c = shared Cell(0)\nbump(c)\nval d = shared Cell(c.v)\nb.m.lock().set(d)\nbump(c)'))
    P(ACCEPT, 'cache_hit', '''func look(b: shared Bx) -> Int {
    val g = b.m.lock()
    if g.get().v > 0 { return g.get().v }
    val c = shared Cell(1)
    bump(c)
    g.set(c)
    return c.v
}
''', put='val n = look(b)')
    P(ACCEPT, 'build_then_publish', '''func mk(n: Int) -> shared Cell {
    val c = shared Cell(n)
    bump(c)
    return c
}
func put(b: shared Bx) {
    val c = mk(3)
    bump(c)
    b.m.lock().set(c)
}
''')
    P(ACCEPT, 'init_lock', '''object Kb {
    val m: Mutex[shared Cell]
    init(c: shared Cell) {
        c.v = 3
        self.m = Mutex(c)
    }
    func up() { self.m.lock().get().v += 1 }
}
func mk() -> shared Kb { return shared Kb(shared Cell(0)) }
''', mk='val b = mk()', put='for i in range(1000) { b.up() }', see='for i in range(1000) { b.up() }')
    P(ACCEPT, 'local_service', '''object Kb {
    val m: Mutex[shared Cell]
    init(c: shared Cell) { self.m = Mutex(c) }
    func up() { self.m.lock().get().v += 1 }
}
func put(b: shared Bx) {
    val c = shared Cell(0)
    val k = shared Kb(c)
    k.up()
    c.v += 1
    see(b)
}
''')
    P(ACCEPT, 'swap', F(C + '''var last = c
for i in range(3) {
    val n = shared Cell(i)
    bump(n)
    last = n
}
''' + 'b.m.lock().set(last)'))
    P(ACCEPT, 'two_new', '''func put(b: shared Bx, o: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    val d = shared Cell(0)
    bump(d)
    o.m.lock().set(d)
}
''', mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val o = b', put='put(b, o)')
    P(ACCEPT, 'list_build', '''func put(b: shared Bl) {
    val n = shared Nl(shared Cell(0))
    for i in range(3) {
        val c = shared Cell(i)
        bump(c)
        n.kids.push(c)
    }
    b.m.lock().set(n)
}
''', **BL)
    P(ACCEPT, 'other_task_fields', F(C + S) + '''func work(b: shared Bx) {
    val mine = shared Cell(0)
    for i in range(3) { put(b) }
    bump(mine)
}
''', put='work(b)')


def refused_for_another_reason():
    P(OVER, 'param', F('bump(c)\n' + S, 'b: shared Bx, c: shared Cell'), put='put(b, shared Cell(0))')
    P(OVER, 'other_lock', F(C + S + 'bump(c)'), mk='val b = shared Bx(Mutex(shared Cell(0)))\n    val o = shared Bx(Mutex(shared Cell(0)))', see='see(o)')
    P(OVER, 'list_push', F(C + 'bump(c)\nb.m.lock().get().kids.push(c)\nval d = shared Cell(3)\nbump(d)', 'b: shared Bl'), **BL)
    P(OVER, 'visitor_param', '''func with(b: shared Bx, f: func(shared Cell) -> Void) {
    val c = shared Cell(0)
    f(c)
    c.v += 1
    b.m.lock().set(c)
}
''', put='with(b, func(x: shared Cell) { x.v += 1 })')


MK = '''func mk(b: shared Bx) -> shared Cell {
    val c = shared Cell(0)
    b.m.lock().set(c)
    return c
}
'''
PAIR = '''object Pair {
    val a: shared Cell
    val z: shared Cell
}
'''
SINK = '''interface Sink { func send(b: shared Bx, c: shared Cell) -> shared Cell }
object Ps impl Sink {
    val n: Int
    func send(b: shared Bx, c: shared Cell) -> shared Cell {
        %s
        return shared Cell(0)
    }
}
func go(var s: Sink, b: shared Bx) {
    val c = shared Cell(0)
    val d = s.send(b, c)
    bump(c)
}
func put(b: shared Bx) {
    var p = Ps(1)
    go(p, b)
}
'''


def given_back():
    """The object comes to its name from a call that put it in the lock."""
    def two(name, body, pre=MK, stored='b.m.lock().set(c)'):
        """The race, and the same where the callee leaves the lock alone."""
        P(REJECT, name, F(body, pre=pre))
        P(ACCEPT, name + '_not_stored', F(body, pre=pre.replace(stored, 'b.m.lock().get().v += 1')))
    two('back_assigned', 'var x = shared Cell(0)\nx = mk(b)\nbump(x)')
    two('back_in_list', 'val l = [mk(b)]\nbump(l[0])')
    two('back_in_loop', 'for c in [mk(b)] { bump(c) }')
    two('back_in_enum', 'match En.A(mk(b)) {\n    En.A(x) -> { bump(x) }\n    En.B -> {}\n}', MK + 'enum En { A(shared Cell), B }\n')
    two('back_in_tuple', 'val (c, n) = mk2(b)\nbump(c)', MK + 'func mk2(b: shared Bx) -> (shared Cell, Int) { return (mk(b), 1) }\n')
    two('back_through_param', 'val r = call(func() -> shared Cell { return mk(b) })\nbump(r)', MK + 'func call(f: func() -> shared Cell) -> shared Cell { return f() }\n')
    two('back_mapped', 'val l = [1].map(func(i: Int) -> shared Cell { return mk(b) })\nbump(l[0])')
    two('back_from_task', 'val u = spawn("u") { return mk(b) }\nval c = await u\nbump(c)')
    P(REJECT, 'back_same', F('var x = shared Cell(0)\nb.m.lock().set(x)\nx = same(x)\nbump(x)', pre='func same(c: shared Cell) -> shared Cell { return c }\n'))
    P(REJECT, 'stored_by_task', F(C + 'val u = spawn("u") {\n    b.m.lock().set(c)\n    return 1\n}\nval k = await u\nbump(c)'))
    P(ACCEPT, 'used_before_task', F(C + 'bump(c)\nval u = spawn("u") {\n    b.m.lock().set(c)\n    return 1\n}\nval k = await u'))
    P(REJECT, 'stored_by_interface', SINK % 'b.m.lock().set(c)')
    P(ACCEPT, 'read_by_interface', SINK % 'c.v += 1')
    P(REJECT, 'global_mapped', GG + '''func mkg(i: Int) -> shared Cell {
    val c = shared Cell(i)
    G.lock().set(c)
    return c
}
func put(n: Int) {
    val l = [1].map(mkg)
    bump(l[0])
}
''', put='put(1)', **GL)


def another_object():
    """The name holds another object by the time it is used."""
    turn = '''object Pr {
    var cur: shared Cell
    init() { self.cur = shared Cell(0) }
    func add(b: shared Bx) {
        if self.cur.v == 50 {
            b.m.lock().set(self.cur)
            %s
        }
        self.cur.v += 1
    }
}
func put(b: shared Bx) {
    var p = Pr()
    for i in range(200) { p.add(b) }
}
'''
    P(ACCEPT, 'field_refilled', turn % 'self.cur = shared Cell(0)')
    P(REJECT, 'field_refilled_with_the_old', turn % 'val old = self.cur\n            self.cur = shared Cell(0)\n            self.cur = old')
    P(REJECT, 'field_kept', turn.replace('v == 50', 'v > 50') % 'self.cur.v += 1')
    P(ACCEPT, 'swapped_out', F('var cur = shared Cell(0)\ncur.v += 1\nval full = cur\ncur = shared Cell(0)\nb.m.lock().set(full)\nbump(cur)'))
    P(REJECT, 'swapped_back', F('var cur = shared Cell(0)\ncur.v += 1\nval full = cur\ncur = shared Cell(0)\nb.m.lock().set(full)\ncur = full\nbump(cur)'))
    P(ACCEPT, 'made_again_by_a_call', F('for i in range(3) {\n    val c = same(mk0())\n    bump(c)\n    b.m.lock().set(c)\n}', pre='func mk0() -> shared Cell { return shared Cell(0) }\nfunc same(c: shared Cell) -> shared Cell { return c }\n'))


def no_use():
    """What is done with the object after the store touches nothing in it."""
    P(ACCEPT, 'wrapped_after', F(C + S + 'val n = Nd(c)'))
    P(ACCEPT, 'returned_after', F(C + S + 'val n = same(c)', pre='func same(c: shared Cell) -> shared Cell { return c }\n'))
    P(ACCEPT, 'stored_twice', F(C + 'store(b, c)\nstore(b, c)', pre=ST))
    P(REJECT, 'stored_twice_then_used', F(C + 'store(b, c)\nstore(b, c)', pre='func store(b: shared Bx, c: shared Cell) {\n    bump(c)\n    b.m.lock().set(c)\n}\n'))
    P(ACCEPT, 'stored_by_callee_then_held', F(C + 'store(b, c)\nval g = b.m.lock()\nbump(c)', pre=ST))
    P(REJECT, 'stored_by_callee_other_held', F(C + 'store(b, c)\nval g = G.lock()\nbump(c)', pre=ST + 'val G = Mutex(0)\n'))
    P(ACCEPT, 'deferred_under_the_guard', F(C + 'defer c.v = 7\nval g = b.m.lock()\ng.set(c)\nc.v = 1'))
    P(REJECT, 'deferred_past_the_guard', F(C + 'defer bump(c)\nif true {\n    val g = b.m.lock()\n    g.set(c)\n}'))
    P(ACCEPT, 'read_under_read_guard', F(C + 'b.m.write().set(c)\nval g = b.m.read()\nval n = rd(c)', 'b: shared Rw'), **RW)
    P(REJECT, 'written_under_read_guard', F(C + 'b.m.write().set(c)\nval g = b.m.read()\nbump(c)', 'b: shared Rw') + '''func serr(b: shared Rw) {
    var n = 0
    for i in range(20000) {
        val g = b.m.read()
        n += g.get().v
    }
    println("{n >= 0}")
}
''', mk=RW['mk'], see='serr(b)')
    job = '''object Job {
    %s id: Int
    var done: Int
    init(id: Int) {
        self.id = id
        self.done = 0
    }
}
object Qu { val m: Mutex[shared Job] }
func put(b: shared Qu) -> Int {
    val own = Mutex(0)
    val j = shared Job(1)
    b.m.lock().set(j)
    var n = 0
    for i in range(2000) {
        own.lock().set(i)
        n += j.id
    }
    return n
}
func work(b: shared Qu) {
    for i in range(20000) {
        val g = b.m.lock()
        %s
    }
}
'''
    at = dict(mk='val b = shared Qu(Mutex(shared Job(0)))', put='val n = put(b)', see='work(b)')
    named = job.replace('    var done: Int\n', '    var done: Int\n    readonly func number() -> Int { return self.id }\n').replace('n += j.id', 'n += j.number()')
    P(ACCEPT, 'val_field_by_method', named % ('val', 'g.get().done += 1'), **at)
    P(REJECT, 'var_field_by_method', named % ('var', 'g.get().id += 1'), **at)
    P(ACCEPT, 'val_field', job % ('val', 'g.get().done += 1'), **at)
    P(REJECT, 'var_field', job % ('var', 'g.get().id += 1'), **at)


def not_another_object():
    """A new object in the place, and the old one under that name all the same."""
    wr = 'object Wr {\n    var c: shared Cell\n    init() { self.c = shared Cell(0) }\n}\n'
    for how, make in (('', 'shared Wr()'), ('_value', 'Wr()')):
        P(REJECT, 'part_put_back' + how, F(f'var cur = {make}\nval full = cur.c\ncur = {make}\nb.m.lock().set(full)\ncur.c = full\nbump(cur.c)', pre=wr))
    keep = '''object Kp {
    val nd: shared Wr
    init() { self.nd = shared Wr() }
    func put(b: shared Bx) {
        %s
        bump(self.nd.c)
    }
}
func put(b: shared Bx) {
    var k = Kp()
    k.put(b)
}
'''
    P(REJECT, 'owner_has_two_names', wr + keep % 'val n = self.nd\n        val old = n.c\n        b.m.lock().set(self.nd.c)\n        self.nd.c = shared Cell(0)\n        n.c = old')
    P(REJECT, 'owner_named_before', wr + keep % 'val n = self.nd\n        self.nd.c = shared Cell(0)\n        val h = n.c\n        b.m.lock().set(h)')
    P(REJECT, 'owner_given_twice', wr + F('val p = shared Wr()\ngo(p, p, b)').replace('func put', '''func go(p: shared Wr, q: shared Wr, b: shared Bx) {
    val old = q.c
    b.m.lock().set(p.c)
    p.c = shared Cell(0)
    q.c = old
    bump(p.c)
}
func put'''))
    P(REJECT, 'closure_reads_the_place', F('''var cur = shared Cell(0)
val h = shared Nd(cur)
val grab = func() { h.c = cur }
cur = shared Cell(0)
grab()
b.m.lock().set(h.c)
bump(cur)'''))
    # A `return` of a lambda is not one of the callee it stands in.
    for name, use in (('called', 'bump(f())'), ('mapped', 'val l = [1].map(func(i: Int) -> shared Cell { return c })\n    bump(l[0])')):
        P(REJECT, 'callee_lambda_' + name, F(C + S + 'touch(c)', pre='func touch(c: shared Cell) {\n    val f = func() -> shared Cell { return c }\n    ' + use + '\n}\n'))
    # The block is left before the guard is there: the deferred use has no lock.
    P(REJECT, 'deferred_and_left', F(C + S + 'defer bump(c)\nif k == 0 { return }\nval g = b.m.lock()\ng.get().v += k', 'b: shared Bx, k: Int'), put='put(b, r % 2)')
    P(REJECT, 'deferred_and_next_turn', F(C + S + 'for i in range(4) {\n    defer bump(c)\n    if i % 2 == 0 { continue }\n    val g = b.m.lock()\n    g.get().v += 1\n}'))
    P(REJECT, 'deferred_never_locked', F(C + S + 'defer bump(c)\nif c.v == 0 { println("0") }'))


def one_container():
    """Correct, and refused: the rule keeps no two parts of a value apart, and
    does not follow what a method leaves in a field of its caller's object (#3891)."""
    P(OVER, 'other_field', F('val p = Pair(shared Cell(0), shared Cell(1))\nb.m.lock().set(p.a)\nbump(p.z)', pre=PAIR))
    P(OVER, 'other_element', F('val xs = [shared Cell(0), shared Cell(1)]\nb.m.lock().set(xs[0])\nbump(xs[1])'))
    P(OVER, 'refilled_by_a_method', '''object Pr {
    var cur: shared Cell
    init() { self.cur = shared Cell(0) }
    func flush(b: shared Bx) {
        b.m.lock().set(self.cur)
        self.cur = shared Cell(0)
    }
    func add(b: shared Bx) {
        if self.cur.v == 50 { self.flush(b) }
        self.cur.v += 1
    }
}
func put(b: shared Bx) {
    var p = Pr()
    for i in range(200) { p.add(b) }
}
''')


def through_a_channel():
    """What was stored goes through a channel of the function (#3890): the name
    it is received under is another name of it, and so is the one it was sent
    under when what was received is stored."""
    ch = 'val ch = Channel[shared Cell](4)\n'
    got = 'val d: shared Cell = ch.recv()\n'
    P(REJECT, 'through_a_channel', F(ch + C + S + 'ch.send(c)\n' + got + 'bump(d)'))
    P(ACCEPT, 'channel_has_another', F(ch + C + S + 'ch.send(shared Cell(1))\n' + got + 'bump(d)'))
    P(REJECT, 'channel_sent_before', F(ch + C + 'ch.send(c)\n' + S + got + 'bump(d)'))
    P(REJECT, 'channel_got_before', F(ch + C + 'ch.send(c)\n' + got + S + 'bump(d)'))
    P(REJECT, 'channel_direct', F(ch + C + S + 'ch.send(c)\nbump(ch.recv())'))
    P(REJECT, 'channel_next', F(ch + C + S + 'ch.send(c)\nch.close()\nval d = ch.next()\nif d != null { bump(d) }'))
    P(REJECT, 'channel_or_stop', F(ch + C + S + 'val k = ch.send_or_stop(c)\nval d = ch.recv_or_stop()\nif d != null { bump(d) }'))
    P(REJECT, 'channel_of_lists', F('val ch = Channel[[shared Cell]](4)\n' + C + S + 'ch.send([c])\nval d: [shared Cell] = ch.recv()\nbump(d[0])'))
    P(REJECT, 'channel_of_nodes', F('val ch = Channel[Nd](4)\n' + C + S + 'ch.send(Nd(c))\nval d: Nd = ch.recv()\nbump(d.c)'))
    P(REJECT, 'channel_store_callee', F(ch + C + 'store(b, c)\nch.send(c)\n' + got + 'bump(d)', pre=ST))
    P(REJECT, 'channel_returned', '''func mk2(b: shared Bx) -> shared Cell {
    val ch = Channel[shared Cell](4)
    val c = shared Cell(0)
    b.m.lock().set(c)
    ch.send(c)
    return ch.recv()
}
func put(b: shared Bx) { bump(mk2(b)) }
''')
    P(REJECT, 'channel_got_stored', F(ch + C + 'ch.send(c)\n' + got + 'b.m.lock().set(d)\nbump(c)'))
    P(ACCEPT, 'channel_used_then_stored', F(ch + C + 'ch.send(c)\n' + got + 'bump(d)\nb.m.lock().set(d)'))
    P(REJECT, 'channel_sent_twice', F(ch + C + 'ch.send(c)\nch.send(c)\n' + got + 'b.m.lock().set(d)\nval e: shared Cell = ch.recv()\nbump(e)'))
    P(REJECT, 'channel_sent_again', F(ch + 'ch.send(shared Cell(0))\nfor i in range(3) {\n    ' + got + '    bump(d)\n    b.m.lock().set(d)\n    ch.send(d)\n}'))
    P(REJECT, 'channel_next_turn', F(ch + 'for i in range(4) {\n    if i % 2 == 0 {\n        ' + C + '        ' + S + '        ch.send(c)\n    } else {\n        ' + got + '        bump(d)\n    }\n}'))
    two = ch + 'val c2 = Channel[shared Cell](4)\n'
    P(REJECT, 'two_channels', F(two + C + S + 'ch.send(c)\nc2.send(ch.recv())\nval e: shared Cell = c2.recv()\nbump(e)'))
    P(REJECT, 'two_channels_back', F(two + C + 'ch.send(c)\nc2.send(ch.recv())\nval e: shared Cell = c2.recv()\nb.m.lock().set(e)\nbump(c)'))
    P(ACCEPT, 'other_channel', F(two + 'c2.send(shared Cell(3))\n' + C + S + 'ch.send(c)\nval d: shared Cell = c2.recv()\nbump(d)'))
    P(ACCEPT, 'channel_held', F(ch + C + 'ch.send(c)\nval g = b.m.lock()\ng.set(c)\n' + got + 'bump(d)'))
    P(ACCEPT, 'channel_stored_again', F(ch + C + S + 'ch.send(c)\n' + got + 'b.m.lock().set(d)'))
    # The name of a worker holds another object on each turn.
    P(ACCEPT, 'channel_each_turn', F(ch + 'for i in range(3) {\n    val c = shared Cell(i)\n    bump(c)\n    ch.send(c)\n    ' + got + '    bump(d)\n    b.m.lock().set(d)\n}'))
    P(ACCEPT, 'pipeline', F(two + 'for i in range(3) {\n    val c = shared Cell(i)\n    ch.send(c)\n    ' + got + '    bump(d)\n    c2.send(d)\n    val e: shared Cell = c2.recv()\n    bump(e)\n    b.m.lock().set(e)\n}'))
    P(ACCEPT, 'worker', F('for i in range(3) {\n    val job: shared Cell = ch.recv()\n    bump(job)\n    b.m.lock().set(job)\n}', 'b: shared Bx, ch: shared Channel[shared Cell]'), put='val ch = shared Channel[shared Cell](4)\n            for i in range(3) { ch.send(shared Cell(i)) }\n            put(b, ch)')
    P(ACCEPT, 'worker_task', F('''val ch = shared Channel[shared Cell](4)
val u = spawn("u") {
    for i in range(3) {
        val job: shared Cell = ch.recv()
        bump(job)
        b.m.lock().set(job)
    }
    return 1
}
for i in range(3) {
    val c = shared Cell(i)
    c.v += 1
    ch.send(c)
}
val k = await u'''))


def through_a_second_lock():
    """Used with a lock held, and not the one another thread takes (#3890)."""
    m = 'val l = Mutex(c)\n'
    P(REJECT, 'under_another_lock', F(C + 'val l = Mutex(shared Cell(0))\n' + S + 'val g = l.lock()\ng.set(c)\nbump(g.get())'))
    P(ACCEPT, 'another_lock_has_another', F(C + 'val l = Mutex(shared Cell(0))\n' + S + 'val g = l.lock()\ng.set(shared Cell(3))\nbump(g.get())'))
    P(REJECT, 'second_set_before', F(C + 'val l = Mutex(shared Cell(0))\nl.lock().set(c)\n' + S + 'val g = l.lock()\nbump(g.get())'))
    P(REJECT, 'second_made', F(C + m + S + 'bump(l.lock().get())'))
    P(REJECT, 'second_field', F(C + m + S + 'for i in range(20000) { l.lock().get().v += 1 }'))
    P(REJECT, 'second_named', F(C + m + S + 'val g = l.lock()\nval x = g.get()\nbump(x)'))
    P(REJECT, 'second_own_name', F(C + m + S + 'val g = l.lock()\nbump(c)'))
    P(REJECT, 'second_callee', F(C + m + S + 'us(l)', pre='func us(l: Mutex[shared Cell]) {\n    for i in range(20000) { l.lock().get().v += 1 }\n}\n'))
    P(REJECT, 'second_guard_callee', F(C + m + S + 'us(l.lock())', pre='func us(g: MutexGuard[shared Cell]) { bump(g.get()) }\n'))
    P(REJECT, 'second_rw', F(C + 'val l = RWLock(c)\n' + S + 'val g = l.write()\nbump(g.get())'))
    P(REJECT, 'second_handle', F(C + 'val l = shared Mutex(c)\nval e = l\n' + S + 'val g = e.lock()\nbump(g.get())'))
    P(REJECT, 'second_object', F(C + 'val l = shared Bx(Mutex(shared Cell(0)))\nstore(b, c)\nstore(l, c)\nsee(l)', pre=ST))
    P(REJECT, 'second_push', F(C + 'val l = shared Bl(Mutex(shared Nl(shared Cell(0))))\n' + S + 'l.m.lock().get().kids.push(c)\nsbl(l)'))
    P(REJECT, 'second_task', F(C + 'val l = shared Mutex(c)\n' + S + 'val u = spawn("u") {\n    val g = l.lock()\n    bump(g.get())\n    return 1\n}\nval k = await u'))
    P(ACCEPT, 'second_before', F(C + m + 'if true {\n    val g = l.lock()\n    bump(g.get())\n}\n' + S))
    P(ACCEPT, 'second_with_the_first', F(C + m + 'val h = b.m.lock()\nh.set(c)\nval g = l.lock()\nbump(g.get())'))
    P(ACCEPT, 'second_is_the_first', F(C + 'val l = b\n' + S + 'l.m.lock().set(c)\nval g = l.m.lock()\nbump(g.get())'))
    P(ACCEPT, 'second_each_turn', F('for i in range(3) {\n    val c = shared Cell(i)\n    val l = Mutex(c)\n    if true {\n        val g = l.lock()\n        bump(g.get())\n    }\n    ' + S + '}'))
    sv = '''object Sv {
    val l: Mutex[shared Cell]
    init(b: shared Bx) {
        val c = shared Cell(0)
        b.m.lock().set(c)
        self.l = Mutex(%s)
    }
    func up() {
        val g = self.l.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Sv(b)
    s.up()
}
'''
    P(REJECT, 'second_of_an_init', sv % 'c')
    P(ACCEPT, 'second_of_an_init_other', sv % 'shared Cell(1)')
    both = 'func both(b: shared Bx, l: shared Bx) {\n    val c = shared Cell(0)\n    val e = %s\n    b.m.lock().set(c)\n    l.m.lock().set(e)\n}\n'
    two = 'val l = shared Bx(Mutex(shared Cell(0)))\nboth(b, l)\nsee(l)'
    P(REJECT, 'second_both_in_callee', F(two, pre=both % 'c'))
    P(ACCEPT, 'second_both_in_callee_other', F(two, pre=both % 'shared Cell(1)'))
    P(REJECT, 'second_both_deep', F(two.replace('both(b, l)', 'deep(l, b)'), pre=both % 'c' + 'func deep(x: shared Bx, y: shared Bx) { both(y, x) }\n'))
    mkl = 'func mkl(b: shared Bx) -> shared Bx {\n    val c = shared Cell(0)\n    b.m.lock().set(c)\n    return shared Bx(Mutex(%s))\n}\n'
    P(REJECT, 'second_of_the_result', F('val l = mkl(b)\nsee(l)', pre=mkl % 'c'))
    P(ACCEPT, 'second_of_the_result_other', F('val l = mkl(b)\nsee(l)', pre=mkl % 'shared Cell(1)'))
    P(ACCEPT, 'engine_with_a_lock_of_its_own', F(C + 'val e = shared En(b, Mutex(shared Cell(0)))\n' + S + 'e.run()', pre='''object En {
    val b: shared Bx
    val l: Mutex[shared Cell]
    func run() {
        val g = self.l.lock()
        bump(g.get())
    }
}
'''))


def which_lock_and_when():
    """Which locks an object is in, and when (#3890)."""
    # Reject: the second lock is declared after the store.
    P(REJECT, 'second_after', '''func put(b: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    val l = Mutex(c)
    val g = l.lock()
    bump(g.get())
}
''')
    P(REJECT, 'second_after_set', '''func put(b: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    val l = Mutex(shared Cell(0))
    l.lock().set(c)
    val g = l.lock()
    bump(g.get())
}
''')
    P(REJECT, 'second_after_in_a_block', '''func put(b: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    if true {
        val l = Mutex(c)
        val g = l.lock()
        bump(g.get())
    }
}
''')
    P(REJECT, 'second_after_callee', '''func us(l: Mutex[shared Cell]) { bump(l.lock().get()) }
func put(b: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    us(Mutex(c))
}
''')
    # Reject: a lock with two names, or a field of one.
    P(REJECT, 'second_in_a_field', '''object Sa {
    val b: shared Bx
}
object Sb {
    val b: shared Bx
    init(b: shared Bx) { self.b = b }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    var s = Sa(l)
    val c = shared Cell(0)
    b.m.lock().set(c)
    s.b.m.lock().set(c)
    see(l)
}
''')
    P(REJECT, 'second_two_parameters', '''func ali(b: shared Bx, x: shared Bx, y: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    x.m.lock().set(c)
    see(y)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    ali(b, l, l)
}
''')
    # Reject: one line, or one parameter, that is two locks.
    P(REJECT, 'one_line_two_locks', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    for i in range(2) {
        val x = [b, l]
        val g = x[i].m.lock()
        g.set(c)
    }
    see(l)
}
''')
    P(REJECT, 'locks_in_a_list', '''func both(ls: [shared Bx]) {
    val c = shared Cell(0)
    for x in ls { x.m.lock().set(c) }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    both([b, l])
    see(l)
}
''')
    P(REJECT, 'list_of_locks_given', '''func st2(ls: [shared Bx], c: shared Cell) { for x in ls { x.m.lock().set(c) } }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    st2([b, l], c)
    see(l)
}
''')
    P(REJECT, 'pair_of_locks', '''object Pr {
    val x: shared Bx
    val y: shared Bx
}
func both(p: Pr) {
    val c = shared Cell(0)
    p.x.m.lock().set(c)
    p.y.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val p = Pr(b, l)
    both(p)
    see(l)
}
''')
    P(REJECT, 'pair_of_locks_method', '''object Pr {
    val x: shared Bx
    val y: shared Bx
    func both() {
        val c = shared Cell(0)
        self.x.m.lock().set(c)
        self.y.m.lock().set(c)
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val p = shared Pr(b, l)
    p.both()
    see(l)
}
''')
    P(REJECT, 'pair_of_locks_self', '''object Hh {
    val b: shared Bx
    val l: shared Bx
    func go() {
        val c = shared Cell(0)
        self.b.m.lock().set(c)
        self.l.m.lock().set(c)
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    var h = Hh(b, l)
    h.go()
    see(l)
}
''')
    P(REJECT, 'one_guard_two_locks', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    var g = b.m.lock()
    g.set(c)
    g = l.m.lock()
    g.set(c)
    bump(g.get())
}
''')
    # Reject: the lock goes through a channel.
    P(REJECT, 'lock_in_a_channel', '''func put(b: shared Bx) {
    val ch = Channel[shared Bx](4)
    val c = shared Cell(0)
    ch.send(shared Bx(Mutex(c)))
    val x: shared Bx = ch.recv()
    b.m.lock().set(c)
    see(x)
}
''')
    P(REJECT, 'lock_sent_then_stored', '''func put(b: shared Bx) {
    val ch = Channel[shared Bx](4)
    val c = shared Cell(0)
    val l = shared Bx(Mutex(c))
    ch.send(l)
    b.m.lock().set(c)
    val x: shared Bx = ch.recv()
    see(x)
}
''')
    P(REJECT, 'lock_sent_with_it', '''func put(b: shared Bx) {
    val ch = Channel[shared Bx](4)
    val c = shared Cell(0)
    b.m.lock().set(c)
    ch.send(shared Bx(Mutex(c)))
    val x: shared Bx = ch.recv()
    see(x)
}
''')
    P(REJECT, 'lock_back_then_stored', '''func put(b: shared Bx) {
    val ch = Channel[shared Bx](4)
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    ch.send(l)
    val x: shared Bx = ch.recv()
    b.m.lock().set(c)
    x.m.lock().set(c)
    see(l)
}
''')
    P(REJECT, 'lock_of_an_init_in_a_channel', '''object Kp {
    val m: Mutex[shared Cell]
    init(b: shared Bx) {
        val c = shared Cell(0)
        b.m.lock().set(c)
        self.m = Mutex(c)
    }
    func go() {
        val g = self.m.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val ch = Channel[shared Kp](4)
    ch.send(shared Kp(b))
    val k: shared Kp = ch.recv()
    k.go()
}
''')
    # Reject: a function value fills both.
    P(REJECT, 'lambda_fills_both', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val f = func(x: shared Bx, y: shared Bx) {
        val c = shared Cell(0)
        x.m.lock().set(c)
        y.m.lock().set(c)
    }
    f(b, l)
    see(l)
}
''')
    P(REJECT, 'lambda_given_fills_both', '''func ap(f: func(shared Bx, shared Bx) -> Void, x: shared Bx, y: shared Bx) { f(x, y) }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    ap(func(x: shared Bx, y: shared Bx) {
        val c = shared Cell(0)
        x.m.lock().set(c)
        y.m.lock().set(c)
    }, b, l)
    see(l)
}
''')
    # Accept: the second lock has another object by then.
    P(ACCEPT, 'refilled_before', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    l.m.lock().set(c)
    see(l)
    l.m.lock().set(shared Cell(1))
    b.m.lock().set(c)
    see(l)
}
''')
    P(ACCEPT, 'refilled_local', '''func put(b: shared Bx) {
    val l = Mutex(shared Cell(0))
    val c = shared Cell(0)
    l.lock().set(c)
    if true {
        val g = l.lock()
        bump(g.get())
    }
    l.lock().set(shared Cell(1))
    b.m.lock().set(c)
    val g = l.lock()
    bump(g.get())
}
''')
    P(ACCEPT, 'refilled_after_callee', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    both(b, l)
    l.m.lock().set(shared Cell(1))
    see(l)
}
''')
    # Accept: only the lock the other thread takes is used.
    P(ACCEPT, 'own_lock_of_the_result', '''func mk(b: shared Bx) -> shared Bx {
    val c = shared Cell(0)
    b.m.lock().set(c)
    return shared Bx(Mutex(c))
}
func put(b: shared Bx) {
    val l = mk(b)
    see(b)
}
''')
    P(ACCEPT, 'own_lock_after_callee', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    both(b, l)
    see(b)
}
''')
    P(ACCEPT, 'own_guard_after_callee', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    both(b, l)
    val g = b.m.lock()
    bump(g.get())
}
''')
    P(ACCEPT, 'both_are_one', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    both(b, b)
    see(b)
}
''')
    P(ACCEPT, 'both_are_one_named', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = b
    both(b, l)
    see(l)
}
''')
    # Accept: a job is sent back or stored, never both.
    P(ACCEPT, 'retry_queue', '''func put(b: shared Bx) {
    val ch = Channel[shared Cell](4)
    for i in range(4) { ch.send(shared Cell(i)) }
    for i in range(4) {
        val d: shared Cell = ch.recv()
        bump(d)
        if d.v % 2 == 0 {
            ch.send(d)
        } else {
            b.m.lock().set(d)
        }
    }
}
''')
    # Over: which object, or which lock, is not told apart (#3891).
    P(OVER, 'second_refilled_by_a_method', '''object Su {
    val b: shared Bx
    val own: Mutex[shared Cell]
    func put(c: shared Cell) { self.b.m.lock().set(c) }
    func keep(c: shared Cell) { self.own.lock().set(c) }
    func go() {
        val g = self.own.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Su(b, Mutex(shared Cell(0)))
    for i in range(3) {
        val c = shared Cell(i)
        s.keep(c)
        s.go()
        s.keep(shared Cell(0))
        s.put(c)
    }
}
''')
    P(OVER, 'two_objects_one_channel', '''func put(b: shared Bx) {
    val ch = Channel[shared Cell](4)
    val c = shared Cell(0)
    val e = shared Cell(1)
    bump(c)
    bump(e)
    ch.send(c)
    ch.send(e)
    val d: shared Cell = ch.recv()
    b.m.lock().set(d)
    bump(e)
}
''')
    P(OVER, 'same_lock_from_a_channel', '''func put(b: shared Bx) {
    val ch = Channel[shared Bx](4)
    val c = shared Cell(0)
    ch.send(b)
    val x: shared Bx = ch.recv()
    b.m.lock().set(c)
    x.m.lock().set(c)
    see(x)
}
''')
    P(OVER, 'same_lock_from_a_list', '''func put(b: shared Bx) {
    val c = shared Cell(0)
    val ls = [b]
    b.m.lock().set(c)
    for x in ls {
        x.m.lock().set(c)
        see(x)
    }
}
''')

    # Reject: the second lock comes back from a call.
    P(REJECT, 'lock_given_back', '''func idb(l: shared Bx) -> shared Bx { return l }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val x = idb(l)
    b.m.lock().set(c)
    l.m.lock().set(c)
    see(x)
}
''')
    P(REJECT, 'lock_from_a_getter', '''object Hg {
    val l: shared Bx
    func lk() -> shared Bx { return self.l }
}
func put(b: shared Bx) {
    val c = shared Cell(0)
    val h = shared Hg(shared Bx(Mutex(shared Cell(0))))
    h.l.m.lock().set(c)
    b.m.lock().set(c)
    see(h.lk())
}
''')
    P(REJECT, 'lock_from_a_registry', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
object Rg {
    val ls: [shared Bx]
    func at(i: Int) -> shared Bx { return self.ls[i] }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val r = shared Rg([l])
    both(b, l)
    see(r.at(0))
}
''')
    P(REJECT, 'lock_handle_given_back', '''func wr(l: shared Mutex[shared Cell]) -> shared Mutex[shared Cell] { return l }
func put(b: shared Bx) {
    val c = shared Cell(0)
    val q = shared Mutex(shared Cell(0))
    val x = wr(q)
    b.m.lock().set(c)
    q.lock().set(c)
    val g = x.lock()
    bump(g.get())
}
''')
    # Reject: a call or a line gives one object the lock of another.
    P(REJECT, 'lock_field_assigned_in_callee', '''object Vb {
    var m: shared Bx
    init(m: shared Bx) { self.m = m }
}
func lk(x: shared Vb, y: shared Vb) { x.m = y.m }
func put(b: shared Bx) {
    val c = shared Cell(0)
    val x = shared Vb(shared Bx(Mutex(shared Cell(0))))
    val y = shared Vb(shared Bx(Mutex(shared Cell(0))))
    lk(x, y)
    x.m.m.lock().set(c)
    b.m.lock().set(c)
    see(y.m)
}
''')
    P(REJECT, 'lock_handle_assigned_in_callee', '''object Vm {
    var m: shared Mutex[shared Cell]
    init(m: shared Mutex[shared Cell]) { self.m = m }
    func use() {
        for i in range(200) {
            val g = self.m.lock()
            for k in range(200) { g.get().v += 1 }
        }
    }
}
func lk(x: shared Vm, y: shared Vm) { x.m = y.m }
func put(b: shared Bx) {
    val c = shared Cell(0)
    val x = shared Vm(shared Mutex(shared Cell(0)))
    val y = shared Vm(shared Mutex(shared Cell(0)))
    lk(x, y)
    x.m.lock().set(c)
    b.m.lock().set(c)
    y.use()
}
''')
    # Reject: two parameters are one lock.
    P(REJECT, 'second_parameter_wraps_it', '''object Wr {
    val b: shared Bx
}
func ali(b: shared Bx, x: shared Bx, h: Wr) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    x.m.lock().set(c)
    see(h.b)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val w = Wr(l)
    ali(b, l, w)
}
''')
    P(REJECT, 'second_parameter_is_self', '''object Wm {
    val b: shared Bx
    func ali(b: shared Bx, x: shared Bx) {
        val c = shared Cell(0)
    b.m.lock().set(c)
        x.m.lock().set(c)
        see(self.b)
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val w = shared Wm(l)
    w.ali(b, l)
}
''')
    P(REJECT, 'second_parameter_hides_it', '''interface Us { readonly func use() }
object Wi impl Us {
    val b: shared Bx
    readonly func use() { see(self.b) }
}
func ali(b: shared Bx, x: shared Bx, h: Us) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    x.m.lock().set(c)
    h.use()
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    var w = Wi(l)
    ali(b, l, w)
}
''')
    # Reject: the lock goes through a channel of an object.
    P(REJECT, 'lock_in_a_channel_field', '''object Ck {
    val q: shared Channel[shared Bx]
}
func put(b: shared Bx) {
    val c = shared Cell(0)
    val x = shared Ck(shared Channel[shared Bx](2))
    val l = shared Bx(Mutex(shared Cell(0)))
    x.q.send(l)
    l.m.lock().set(c)
    b.m.lock().set(c)
    val y: shared Bx = x.q.recv()
    see(y)
}
''')
    P(REJECT, 'lock_in_a_listed_channel', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val qs = [shared Channel[shared Bx](2)]
    qs[0].send(l)
    l.m.lock().set(c)
    b.m.lock().set(c)
    val y: shared Bx = qs[0].recv()
    see(y)
}
''')
    # Reject: what has the second lock runs already, or runs at the end.
    P(REJECT, 'task_of_the_second_first', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    l.m.lock().set(c)
    val u = spawn("u") {
        for r in range(10) { see(l) }
        return 1
    }
    b.m.lock().set(c)
    val k = await u
}
''')
    P(REJECT, 'task_of_the_second_before_both', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val u = spawn("u") {
        see(l)
        return 1
    }
    l.m.lock().set(c)
    b.m.lock().set(c)
    val k = await u
}
''')
    P(REJECT, 'second_used_by_a_drop_block', '''object Dr {
    val l: shared Bx
    drop { see(self.l) }
}
func put(b: shared Bx) {
    val c = shared Cell(0)
    val o = Dr(shared Bx(Mutex(c)))
    b.m.lock().set(c)
}
''')
    P(REJECT, 'second_used_by_a_drop_block_callee', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
object Dr {
    val l: shared Bx
    drop { see(self.l) }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val o = Dr(l)
    both(b, l)
}
''')
    P(REJECT, 'second_used_by_a_drop_of_a_parameter', '''object Dz {
    val l: shared Bx
    drop { see(self.l) }
}
func dz(b: shared Bx, d: Dz) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    d.l.m.lock().set(c)
}
func put(b: shared Bx) {
    dz(b, Dz(shared Bx(Mutex(shared Cell(0)))))
}
''')
    # Reject: the channel has the object of the turn before.
    P(REJECT, 'channel_carries_to_the_next_turn', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val ch = Channel[shared Cell](4)
    for i in range(4) {
        val c = shared Cell(i)
        if flag(i) {
            l.m.lock().set(c)
            ch.send(c)
        } else {
            val d: shared Cell = ch.recv()
            b.m.lock().set(d)
            see(l)
        }
    }
}
''')
    # Reject: more parameters than bits.
    P(REJECT, 'many_parameters', '''func bm(a0: Int, a1: Int, a2: Int, a3: Int, a4: Int, a5: Int, a6: Int, a7: Int, a8: Int, a9: Int, a10: Int, a11: Int, a12: Int, a13: Int, a14: Int, a15: Int, a16: Int, a17: Int, a18: Int, a19: Int, a20: Int, a21: Int, a22: Int, a23: Int, a24: Int, a25: Int, a26: Int, a27: Int, a28: Int, a29: Int, a30: Int, a31: Int, a32: Int, a33: Int, a34: Int, a35: Int, a36: Int, a37: Int, a38: Int, a39: Int, a40: Int, a41: Int, a42: Int, a43: Int, a44: Int, a45: Int, a46: Int, a47: Int, a48: Int, a49: Int, a50: Int, a51: Int, a52: Int, a53: Int, a54: Int, a55: Int, a56: Int, a57: Int, a58: Int, a59: Int, a60: Int, a61: Int, b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    bm(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, b, l)
    see(l)
}
''')
    # Accept: the callee puts it in one lock or in the other.
    P(ACCEPT, 'one_or_the_other', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func route(i: Int, b: shared Bx, l: shared Bx) {
    val c = shared Cell(i)
    if flag(i) { l.m.lock().set(c) } else { b.m.lock().set(c) }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    for i in range(4) { route(i, b, l) }
    see(l)
}
''')
    P(ACCEPT, 'one_or_the_other_return', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func route(i: Int, b: shared Bx, l: shared Bx) {
    val c = shared Cell(i)
    if flag(i) {
        l.m.lock().set(c)
        return
    }
    b.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    for i in range(4) { route(i, b, l) }
    see(l)
}
''')
    P(ACCEPT, 'one_or_the_other_method', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
object Sv {
    val b: shared Bx
    val own: Mutex[shared Cell]
    func send(i: Int) {
        val c = shared Cell(i)
        if flag(i) { self.own.lock().set(c) } else { self.b.m.lock().set(c) }
    }
    func work() {
        val g = self.own.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Sv(b, Mutex(shared Cell(0)))
    for i in range(3) {
        s.send(i)
        s.work()
    }
}
''')
    P(ACCEPT, 'one_or_the_other_worker', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    val ch = Channel[shared Cell](8)
    for i in range(4) { ch.send(shared Cell(i)) }
    for i in range(4) {
        val d: shared Cell = ch.recv()
        if flag(i) { l.m.lock().set(d) } else { b.m.lock().set(d) }
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    P(ACCEPT, 'one_then_another_object', '''func rv(b: shared Bx, l: shared Bx) {
    var c = shared Cell(0)
    l.m.lock().set(c)
    c = shared Cell(1)
    b.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    # Accept: the second lock has another object before the first has this one.
    P(ACCEPT, 'handed_over_in_callee', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    l.m.lock().set(c)
    see(l)
    l.m.lock().set(shared Cell(1))
    b.m.lock().set(c)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    P(ACCEPT, 'handed_over_each_turn', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    for i in range(3) {
        val c = shared Cell(i)
        l.m.lock().set(c)
        see(l)
        l.m.lock().set(shared Cell(0))
        b.m.lock().set(c)
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    P(ACCEPT, 'handed_over_in_method', '''object Sv {
    val b: shared Bx
    val own: Mutex[shared Cell]
    func turn(i: Int) {
        val c = shared Cell(i)
        self.own.lock().set(c)
        self.work()
        self.own.lock().set(shared Cell(0))
        self.b.m.lock().set(c)
    }
    func work() {
        val g = self.own.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Sv(b, Mutex(shared Cell(0)))
    for i in range(3) { s.turn(i)
        s.work() }
}
''')
    # Over: the same two (#3891).
    P(OVER, 'one_or_the_other_two_ifs', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    for i in range(4) {
        val c = shared Cell(i)
        if flag(i) { l.m.lock().set(c) }
        if not flag(i) { b.m.lock().set(c) }
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    P(OVER, 'emptied_by_a_callee', '''func clr(l: shared Bx) { l.m.lock().set(shared Cell(1)) }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    l.m.lock().set(c)
    see(l)
    clr(l)
    b.m.lock().set(c)
    see(l)
}
''')
    P(OVER, 'lock_name_moved_on', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    l.m.lock().set(c)
    see(l)
    var x = l
    x = shared Bx(Mutex(shared Cell(0)))
    b.m.lock().set(c)
    see(x)
}
''')
    P(OVER, 'two_elements_two_locks', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    val cs = [shared Cell(1), shared Cell(2)]
    l.m.lock().set(cs[0])
    b.m.lock().set(cs[1])
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    P(OVER, 'two_parameters_two_locks', '''func ali(b: shared Bx, x: shared Bx, y: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    x.m.lock().set(c)
    see(y)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val e = shared Bx(Mutex(shared Cell(0)))
    ali(b, l, e)
}
''')

    # Reject: a type is met twice, a `var` parameter, a link to itself.
    P(REJECT, 'second_assigned_beside_a_val', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
object Two {
    val p: shared Bx
    var q: shared Bx
    init(p: shared Bx, q: shared Bx) {
        self.p = p
        self.q = q
    }
}
func lk(x: shared Two, y: shared Bx) { x.q = y }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val e = shared Bx(Mutex(shared Cell(0)))
    val t = shared Two(e, e)
    lk(t, l)
    both(b, l)
    see(t.q)
}
''')
    P(REJECT, 'second_through_a_weak_link', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
object Wk {
    val s: shared Bx
    var w: weak Bx
    init(s: shared Bx, l: shared Bx) {
        self.s = s
        self.w = l.weak()
    }
    func use() {
        val q = self.w.shared()
        if q != null { see(q) }
    }
}
func lk(x: shared Wk, l: shared Bx) { x.w = l.weak() }
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val e = shared Bx(Mutex(shared Cell(0)))
    val w = shared Wk(e, e)
    lk(w, l)
    both(b, l)
    w.use()
}
''')
    P(REJECT, 'lock_given_by_a_var_parameter', '''func both(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
func rb(var x: shared Bx, y: shared Bx) { x = y }
func put(b: shared Bx) {
    var x = shared Bx(Mutex(shared Cell(0)))
    val l = shared Bx(Mutex(shared Cell(0)))
    rb(x, l)
    both(b, l)
    see(x)
}
''')
    # Reject: a task of the second lock runs already.
    P(REJECT, 'task_first_one_line_two_locks', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val u = spawn("u") {
        see(l)
        return 1
    }
    for x in [b, l] { x.m.lock().set(c) }
    val k = await u
}
''')
    P(REJECT, 'task_first_store_in_a_task', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val v = spawn("v") {
        l.m.lock().set(c)
        return 1
    }
    val k2 = await v
    val u = spawn("u") {
        see(l)
        return 1
    }
    b.m.lock().set(c)
    val k = await u
}
''')
    P(REJECT, 'two_tasks_one_awaited', '''func st(l: shared Bx) -> Task[Int] {
        spawn("d") {
            for i in range(100) { see(l) }
            return 1
        }
    val u = spawn("u") {
        return 1
    }
    return u.take()
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val u = st(l)
    val k = await u
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
''')
    P(REJECT, 'task_first_of_a_lambda', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val f = func() {
        spawn("d") {
            for i in range(100) { see(l) }
            return 1
        }
    }
    f()
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
''', put='for q in range(100) { see(b) }', see='put(b)', reps=3)
    # Reject: a lambda runs twice.
    P(REJECT, 'lambda_called_twice', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    val f = func(x: shared Bx) { x.m.lock().set(c) }
    f(b)
    f(l)
    see(l)
}
''')
    P(REJECT, 'lambda_given_and_called_twice', '''func ap(f: func(shared Bx) -> Void, x: shared Bx, y: shared Bx) {
    f(x)
    f(y)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val c = shared Cell(0)
    ap(func(x: shared Bx) { x.m.lock().set(c) }, b, l)
    see(l)
}
''')
    P(REJECT, 'lambda_called_twice_in_callee', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    val c = shared Cell(0)
    val f = func(x: shared Bx) { x.m.lock().set(c) }
    f(b)
    f(l)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')
    # Accept: taken out of the one lock before it is put in the other.
    P(ACCEPT, 'queue_then_work', '''object Sv {
    val out: shared Bx
    val own: Mutex[shared Cell]
    func turn(i: Int) {
        val c = shared Cell(i)
        self.own.lock().set(c)
        self.own.lock().set(shared Cell(0))
        self.out.m.lock().set(c)
        val g = self.out.m.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Sv(b, Mutex(shared Cell(0)))
    s.turn(1)
}
''')
    P(ACCEPT, 'pending_to_active', '''func act(b: shared Bx, x: shared Bx) {
    val c = shared Cell(0)
    x.m.lock().set(c)
    see(x)
    x.m.lock().set(shared Cell(0))
    b.m.lock().set(c)
    see(b)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    act(b, l)
}
''')
    P(ACCEPT, 'active_to_pending', '''func act(b: shared Bx, x: shared Bx) {
    val c = shared Cell(0)
    b.m.lock().set(c)
    b.m.lock().set(shared Cell(3))
    x.m.lock().set(c)
    see(x)
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    act(b, l)
}
''')
    # Over: one more reason of #3891 each.
    P(OVER, 'own_lock_beside_out_used', '''object Sv {
    val out: shared Bx
    val own: Mutex[shared Cell]
    func turn(i: Int) {
        val c = shared Cell(i)
        self.own.lock().set(c)
        self.out.m.lock().set(c)
    }
    func work() {
        val g = self.out.m.lock()
        bump(g.get())
    }
}
func put(b: shared Bx) {
    val s = shared Sv(b, Mutex(shared Cell(0)))
    s.turn(1)
    s.work()
}
''')
    P(OVER, 'lock_name_given_a_new_lock', '''func put(b: shared Bx) {
    var cur = shared Bx(Mutex(shared Cell(0)))
    for i in range(3) {
        val c = shared Cell(i)
        cur.m.lock().set(c)
        cur = shared Bx(Mutex(shared Cell(0)))
        b.m.lock().set(c)
    }
    see(cur)
}
''')
    P(OVER, 'third_lock_of_self', '''object Bs {
    val m: Mutex[shared Cell]
    val l: shared Bx
    func go(b: shared Bx) {
        val c = shared Cell(1)
        self.m.lock().set(c)
        b.m.lock().set(c)
        see(self.l)
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    val s = shared Bs(Mutex(shared Cell(0)), l)
    s.go(b)
}
''')
    P(OVER, 'tasks_in_a_list_awaited', '''func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    var us: [Task[Int]] = []
    for i in range(2) {
        val u = spawn("u") {
            see(l)
            return 1
        }
        us.push(u.take())
    }
    for u in us { println("{await u}") }
    val c = shared Cell(0)
    b.m.lock().set(c)
    l.m.lock().set(c)
}
''')
    P(OVER, 'the_one_of_the_turn_before', '''func flag(i: Int) -> Bool { return i % 2 == 0 }
func rv(b: shared Bx, l: shared Bx) {
    var p = shared Cell(0)
    for i in range(3) {
        val c = shared Cell(i)
        l.m.lock().set(c)
        b.m.lock().set(p)
        p = c
    }
}
func put(b: shared Bx) {
    val l = shared Bx(Mutex(shared Cell(0)))
    rv(b, l)
    see(l)
}
''')


def linked_when_made():
    """The lock is made around an object that a global reaches as well: no line
    puts it there afterwards (#3890)."""
    text = '''object Bag {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
}
val bag = shared Bag()
object Lx {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
    func up() { self.c.v += 1 }
}
func lx() -> shared Lx { return shared Lx(%s) }
func use(m: shared Mutex[shared Lx]) {
    val own = Mutex(0)
    for i in range(20000) {
        own.lock().set(i)
        m.lock().get().up()
        %s
    }
}
'''
    at = dict(mk='val m = shared Mutex(lx())', put='use(m)', see='use(m)')
    P(REJECT, 'made_around_a_global', text % ('bag.c', 'if bag.c.v < 0 { return }'), **at)
    # (By its type, what `bag` leads to may be what the lock holds.)
    P(OVER, 'made_around_a_new_one', text % ('shared Cell(0)', 'if bag.c.v < 0 { return }'), **at)
    P(ACCEPT, 'global_not_used', text % ('bag.c', 'if i < 0 { return }'), **at)


def back_from_a_global():
    """What a callee fetches from a global is what was put there (#3872)."""
    # (The task may not write the global: `put` is called beside it.)
    keeper = '''object Hg {
    var c: shared Cell
    init() { self.c = shared Cell(0) }
}
val H = shared Hg()
func keep(c: shared Cell) { H.c = c }
func recall() -> shared Cell { return H.c }
'''
    P(REJECT, 'back_from_a_global', keeper + F(C + 'keep(c)\n' + S + 'val y = recall()\nbump(y)'), put='see(b)', see='put(b)')
    P(ACCEPT, 'global_has_another', keeper + F(C + S + 'val y = recall()\nbump(y)'), put='see(b)', see='put(b)')


def cells():
    for part in (races, correct, refused_for_another_reason, given_back, another_object, no_use, not_another_object, one_container, back_from_a_global,
                 through_a_channel, through_a_second_lock, which_lock_and_when,
                 linked_when_made):
        part()
    groups = (('reject', REJECT), ('accept', ACCEPT), ('over', OVER))
    return [(want, name, text) for want, group in groups for name, text in group.items()]


if __name__ == '__main__':
    runner.cells = cells
    sys.exit(runner.main())
