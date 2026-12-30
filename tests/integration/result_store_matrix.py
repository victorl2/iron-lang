#!/usr/bin/env python3
"""A handle stored in the object that a call gives back (#4024).

`k().a = v`, where `k` returns `h`, puts `v` in `h`: a later use of `h.a` is
one of the object `v` is. Each way to come to the object is crossed with each
way to store into it, with what is done with the object afterwards and with
where that is done (a function the task calls, the task itself, the code
beside the task). A race must be E0379 or E0380 in every checked mode. The
twin stores a handle to an object of its own and must pass, and so must the
one that stores the shared object somewhere else (`other`).

    result_store_matrix.py IRONC [--jobs N] [-k TEXT] [--keep DIR] [--list] [--tsan]

With --tsan the programs are built with the checker off and run: a race must be
reported in the racy ones and none in the others.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PRELUDE = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
object Hold {
    var a: shared Acc
    var l: [shared Acc]
    var m: Map[Int, shared Acc]
    init(a: shared Acc) {
        self.a = a
        self.l = [a]
        self.m = Map[Int, shared Acc]()
    }
    func put(x: shared Acc) { self.a = x }
}
func got(h: shared Hold) -> shared Acc {
    val x = h.m.get(1)
    if x != null { return x }
    return shared Acc(1)
}
object Deep { val h: shared Hold }
object Hook { val f: func() -> shared Hold }
var cur = shared Acc(0)
func bump(a: shared Acc) { for i in range(20000) { a.v += 1 } }
func see(a: shared Acc) {
    var s = 0
    for i in range(20000) { s += a.v }
    println("{s}")
}
'''
R = 'func() -> shared Hold { return %s }'
# How the object is come to, for `h` a `shared Hold`: (declarations, statements
# before, the place `{P}` of the object).
WAYS = {
    'plain':    ('', '', 'h'),
    'renamed':  ('', 'val q = h', 'q'),
    'named':    ('', 'val k = ' + R % 'h', 'k()'),
    'again':    ('', 'val k = ' + R % 'h' + '\nval j = k', 'j()'),
    'calls':    ('', 'val k = ' + R % 'h' + '\nval j = ' + R % 'k()', 'j()'),
    'result':   ('', 'val k = ' + R % 'h' + '\nval q = k()', 'q'),
    'in_body':  ('', 'val k = func() -> shared Hold {\n    val q = h\n    return q\n}', 'k()'),
    'chosen':   ('', 'val k = func() -> shared Hold {\n    if h.a.v < 0 - 5 { return shared Hold(shared Acc(1)) }\n    return h\n}', 'k()'),
    'argument': ('', 'val k = func(x: shared Hold) -> shared Hold { return x }', 'k(h)'),
    'deep':     ('', 'val d = Deep(h)\nval k = ' + R % 'd.h', 'k()'),
    'within':   ('', 'val d = Deep(h)\nval k = func() -> Deep { return d }', 'k().h'),
    'item':     ('', 'val k = func() -> [shared Hold] { return [h] }', 'k()[0]'),
    'late':     ('', 'var k = ' + R % 'shared Hold(shared Acc(1))' + '\nk = ' + R % 'h', 'k()'),
    'field':    ('', 'val o = Hook(' + R % 'h' + ')', 'o.f()'),
    'list':     ('', 'val fs = [' + R % 'h' + ']', 'fs[0]()'),
    'function': ('func same(h: shared Hold) -> shared Hold { return h }\n', '', 'same(h)'),
    'app':      ('func app(g: func() -> shared Hold) -> shared Hold { return g() }\n', 'val k = ' + R % 'h', 'app(k)'),
    'app_lit':  ('func app(g: func() -> shared Hold) -> shared Hold { return g() }\n', '', 'app(' + R % 'h' + ')'),
    'made':     ('func mk(h: shared Hold) -> func() -> shared Hold { return ' + R % 'h' + ' }\n', 'val k = mk(h)', 'k()'),
    'made_now': ('func mk(h: shared Hold) -> func() -> shared Hold { return ' + R % 'h' + ' }\n', '', 'mk(h)()'),
}
# How it is stored: (declarations, statement for the place {P} and the value `v`).
STORES = {
    'field':  ('', '{P}.a = v', 'h.a'),
    'push':   ('', '{P}.l.push(v)', 'h.l[h.l.len() - 1]'),
    'index':  ('', '{P}.l[0] = v', 'h.l[0]'),
    'map':    ('', '{P}.m.put(1, v)', 'got(h)'),
    'method': ('', '{P}.put(v)', 'h.a'),
    'callee': ('func st(h: shared Hold, a: shared Acc) { h.a = a }\n', 'st({P}, v)', 'h.a'),
}
# The function is given to a callee that does it.
G = 'g: func() -> shared Hold, a: shared Acc'
GIVEN = {
    'field':  (f'func st({G}) {{ g().a = a }}\n', 'h.a'),
    'push':   (f'func st({G}) {{ g().l.push(a) }}\n', 'h.l[h.l.len() - 1]'),
    'named':  (f'func st({G}) {{\n    val q = g()\n    q.a = a\n}}\n', 'h.a'),
    'method': (f'func st({G}) {{ g().put(a) }}\n', 'h.a'),
    'deep':   (f'func s2({G}) {{ g().a = a }}\nfunc st({G}) {{ s2(g, a) }}\n', 'h.a'),
    'inner':  (f'func s2(h: shared Hold, a: shared Acc) {{ h.a = a }}\nfunc st({G}) {{ s2(g(), a) }}\n', 'h.a'),
    'wrapped': (f'func s2({G}) {{ g().a = a }}\nfunc st({G}) {{ s2(func() -> shared Hold {{ return g() }}, a) }}\n', 'h.a'),
}
GIVE = {'lambda': ('', R % 'h'), 'local': ('val k = ' + R % 'h', 'k'), 'renamed': ('val k = ' + R % 'h' + '\nval j = k', 'j')}
# A method called on an interface value.
PUTS = 'interface Puts {\n    func put(a: shared Acc)\n    func top() -> shared Acc\n}\n'
ONE = ('object One impl Puts {\n    var a: shared Acc\n    init(a: shared Acc) { self.a = a }\n'
       '    func put(a: shared Acc) { self.a = a }\n    func top() -> shared Acc { return self.a }\n}\n')
TWO = ('object Two impl Puts {\n    var n: Int\n    init() { self.n = 0 }\n    func put(a: shared Acc) { self.n += 1 }\n'
       '    func top() -> shared Acc { return shared Acc(self.n) }\n}\n')
LISTS = ('object One impl Puts {\n    var l: [shared Acc]\n    init(a: shared Acc) { self.l = [a] }\n'
         '    func put(a: shared Acc) { self.l.push(a) }\n    func top() -> shared Acc { return self.l[self.l.len() - 1] }\n}\n')
BACK = ('object Back impl Puts {\n    val h: shared Hold\n    init(h: shared Hold) { self.h = h }\n'
        '    func put(a: shared Acc) { self.h.a = a }\n    func top() -> shared Acc { return self.h.a }\n}\n')
RUNS = PUTS.replace('    func top', '    func run()\n    func top')
ONE_RUNS = ONE.replace('    func top', '    func run() { bump(self.a) }\n    func top')
TWO_RUNS = TWO.replace('    func top', '    func run() { self.n += 2 }\n    func top')
SLOT = 'object Slot {\n    var p: Puts\n    init(p: Puts) { self.p = p.copy() }\n}\n'
NEW = 'var p: Puts = One(shared Acc(1))\n'
IFACE = {
    'one':      (PUTS + ONE, NEW + 'p.put(v)', 'p.top()'),
    'two':      (PUTS + ONE + TWO, NEW + 'p.put(v)', 'p.top()'),
    'lists':    (PUTS + LISTS, NEW + 'p.put(v)', 'p.top()'),
    'given':    (PUTS + ONE + 'func st(var p: Puts, a: shared Acc) { p.put(a) }\n', NEW + 'st(p, v)', 'p.top()'),
    'behind':   (PUTS + BACK, 'var p: Puts = Back(h)\np.put(v)', 'h.a'),
    'behind_two': (PUTS + BACK + TWO, 'var p: Puts = Back(h)\np.put(v)', 'h.a'),
    'behind_given': (PUTS + BACK + 'func st(var p: Puts, a: shared Acc) { p.put(a) }\n', 'var p: Puts = Back(h)\nst(p, v)', 'h.a'),
    'behind_listed': (PUTS + BACK, 'var ps: [Puts] = [Back(h)]\nps[0].put(v)', 'h.a'),
    'behind_result': (PUTS + BACK + 'func mk(h: shared Hold) -> Puts { return Back(h) }\n', 'var p = mk(h)\np.put(v)', 'h.a'),
    'generic':  (PUTS + ONE + 'func st[T: Puts](var p: T, a: shared Acc) { p.put(a) }\n', 'var o = One(shared Acc(1))\nst(o, v)', 'o.a'),
    'in_list':  (PUTS + ONE, 'var ps: [Puts] = [One(shared Acc(1))]\nps[0].put(v)', 'ps[0].top()'),
    'each':     (PUTS + ONE, 'var ps: [Puts] = [One(shared Acc(1))]\nfor i in range(ps.len()) { ps[i].put(v) }', 'ps[0].top()'),
    'back_init': (PUTS + ONE + 'func mk(a: shared Acc) -> Puts {\n    var p: Puts = One(shared Acc(1))\n    p.put(a)\n    return p.take()\n}\n', 'var p = mk(v)', 'p.top()'),
    'runs':     (RUNS + ONE_RUNS, NEW + 'p.put(v)\np.run()', ''),
    'runs_two': (RUNS + ONE_RUNS + TWO_RUNS, NEW + 'p.put(v)\np.run()', ''),
    'runs_given': (RUNS + ONE_RUNS + 'func st(var p: Puts, a: shared Acc) { p.put(a) }\nfunc rn(var p: Puts) { p.run() }\n', NEW + 'st(p, v)\nrn(p)', ''),
    'runs_both': (RUNS + ONE_RUNS + 'func st(var p: Puts, a: shared Acc) {\n    p.put(a)\n    p.run()\n}\n', NEW + 'st(p, v)', ''),
    'runs_list': (RUNS + ONE_RUNS, 'var ps: [Puts] = [One(shared Acc(1))]\nps[0].put(v)\nps[0].run()', ''),
    'slot':     (PUTS + ONE + SLOT, 'val s = shared Slot(One(shared Acc(1)))\nval q = s\nq.p.put(v)', 's.p.top()'),
    'slot_function': (PUTS + ONE + SLOT, 'val s = shared Slot(One(shared Acc(1)))\nval k = func() -> shared Slot { return s }\nk().p.put(v)', 's.p.top()'),
    'function': (PUTS + ONE, 'val o = shared One(shared Acc(1))\nval k = func() -> shared One { return o }\nk().put(v)', 'o.a'),
    'matched':  (PUTS + ONE, NEW + 'p.put(v)', None),
}
USES = {'bump': (True, 'bump({V})'), 'see': (False, 'see({V})')}
# Where the store and the use are: in a function or a method that a task calls,
# in the task itself, or in a function called beside it.
PLACES = ('callee', 'task', 'beside', 'method')


FN_G = 'func(shared Acc) -> shared Hold'
OWN_H = ('object Own {\n    val h: shared Hold\n    func st(a: shared Acc) {\n        val k = ' + R % 'self.h' + '\n        k().a = a\n    }\n}\n')
CH = 'object Ch {\n    val c: Channel[shared Acc]\n    init() { self.c = Channel[shared Acc](2) }\n}\n'
PAIR = ('object Pair {\n    var a: shared Acc\n    var c: shared Acc\n    init(a: shared Acc, c: shared Acc) {\n        self.a = a\n        self.c = c\n    }\n}\n')
TWICE = ('object Both {\n    var c: shared Acc\n    val f: func() -> shared Hold\n    init(c: shared Acc, f: func() -> shared Hold) {\n'
         '        self.c = c\n        self.f = f\n    }\n}\n')
K = 'val k = ' + R % 'h' + '\n'
LAST = 'object Last {\n    var h: shared Hold\n    init(h: shared Hold) { self.h = h }\n}\n'
KEEP = 'val la = shared Last(h)\nval k = func(x: shared Hold) -> shared Hold {\n    la.h = x\n    return x\n}\n'
MOVED = ('object Moved {\n    var h: shared Hold\n    var g: shared Hold\n    init(f: func() -> shared Hold) {\n        self.h = f()\n        self.g = shared Hold(shared Acc(1))\n    }\n'
         '    func move() { self.g = self.h }\n}\n')
FRESH = 'val k = ' + R % 'shared Hold(shared Acc(5))' + '\n'
FRESH_LOCAL = 'val k = func() -> shared Hold {\n    val z = shared Hold(shared Acc(5))\n    return z\n}\n'
APP = 'func app(g: func() -> shared Hold) -> shared Hold { return g() }\n'
SETS = 'interface Sets { func st(%s, a: shared Acc) }\nobject S impl Sets {\n    val n: Int\n    func st(%s, a: shared Acc) { %s }\n}\n'
ARGS = SETS % ('h: shared Hold', 'h: shared Hold', 'h.a = a')
ARGF = SETS % ('g: func() -> shared Hold', 'g: func() -> shared Hold', 'g().a = a')
ARGL = SETS % ('var l: [shared Acc]', 'var l: [shared Acc]', 'l.push(a)')
NOT = 'object N impl Sets {\n    val n: Int\n    func st(h: shared Hold, a: shared Acc) { println("{self.n}") }\n}\n'
NOT_ONLY = 'interface Sets { func st(h: shared Hold, a: shared Acc) }\n' + NOT
# In a function that the task calls: (declarations, statements).
MORE = {
    'self':       (OWN_H, 'var o = Own(h)\no.st(v)\nbump(h.a)'),
    'param':      ('func st(h: shared Hold, a: shared Acc) {\n    ' + K + '    k().a = a\n}\n', 'st(h, v)\nbump(h.a)'),
    'with_param': (f'func st(g: {FN_G}, a: shared Acc) {{ g(shared Acc(7)).a = a }}\n', 'st(func(x: shared Acc) -> shared Hold { return h }, v)\nbump(h.a)'),
    'from_function': ('func st(g: func() -> shared Hold, f: func() -> shared Acc) { g().a = f() }\n',
                      'st(' + R % 'h' + ', func() -> shared Acc { return v })\nbump(h.a)'),
    'from_field': ('func st(g: func() -> shared Hold, b: shared Hold) { g().a = b.a }\n', 'st(' + R % 'h' + ', shared Hold(v))\nbump(h.a)'),
    'gives_back': ('func st(g: func() -> shared Hold, a: shared Acc) -> func() -> shared Hold {\n    g().a = a\n    return g\n}\n', 'val z = st(' + R % 'h' + ', v)\nbump(h.a)'),
    'optional':   ('', 'val k = func() -> shared Hold? { return h }\nval q = k()\nif q != null { q.a = v }\nbump(h.a)'),
    'tuple':      ('', 'val k = func() -> (shared Hold, Int) { return (h, 1) }\nval (q, n) = k()\nq.a = v\nbump(h.a)'),
    'weak':       ('', 'val w = h.weak()\nval k = func() -> weak Hold { return w }\nval q = k().shared()\nif q != null { q.a = v }\nbump(h.a)'),
    'loop':       ('', K + 'for i in range(2) {\n    if i == 1 { bump(h.a) }\n    k().a = v\n}'),
    'in_lambda':  ('', K + 'val s = func() { k().a = v }\ns()\nbump(h.a)'),
    'in_lambda_param': ('', K + 'val s = func(x: shared Acc) { k().a = x }\ns(v)\nbump(h.a)'),
    'used_in_lambda': ('', K + 'k().a = v\nval s = func() { bump(k().a) }\ns()'),
    'used_by_name': ('', K + 'k().a = v\nbump(k().a)'),
    'for_each':   ('func st(g: func() -> [shared Hold], a: shared Acc) { for q in g() { q.a = a } }\n', 'st(func() -> [shared Hold] { return [h] }, v)\nbump(h.a)'),
    'channel':    (CH, 'val c = shared Ch()\nval k = func() -> shared Ch { return c }\nk().c.send(v)\nval x = c.c.recv()\nif x != null { bump(x) }'),
    # A lambda that is run where it is written.
    'app_result': (APP, 'val q = app(' + R % 'h' + ')\nq.a = v\nbump(h.a)'),
    'app_put':    (APP, 'val q = app(func() -> shared Hold {\n    val z = h\n    return z\n})\nq.put(v)\nbump(h.a)'),
    'app_in_object': (APP, 'val o = Deep(app(' + R % 'h' + '))\no.h.a = v\nbump(h.a)'),
    'app_generic': ('func app[T](g: func() -> T) -> T { return g() }\n', 'val q = app(' + R % 'h' + ')\nq.a = v\nbump(h.a)'),
    'app_in_lambda': (APP, 'val k = ' + R % ('app(' + R % 'h' + ')') + '\nk().a = v\nbump(h.a)'),
    'init_runs':  ('object Ran {\n    var h: shared Hold\n    init(g: func() -> shared Hold) { self.h = g() }\n}\n',
                   'val o = shared Ran(' + R % 'h' + ')\no.h.a = v\nbump(h.a)'),
    # What a call is given is a new object, which the callee keeps.
    'kept_lambda': (LAST, KEEP + 'k(shared Hold(shared Acc(1))).a = v\nbump(la.h.a)'),
    'kept_result': (LAST, KEEP + 'val q = k(shared Hold(shared Acc(1)))\nq.a = v\nbump(la.h.a)'),
    'kept_in_place': (LAST, KEEP.replace('val k = ', 'val q = (')[:-1] + ')(shared Hold(shared Acc(1)))\nq.a = v\nbump(la.h.a)'),
    'kept_function': (LAST + 'func keep(la: shared Last, x: shared Hold) -> shared Hold {\n    la.h = x\n    return x\n}\n',
                      'val la = shared Last(h)\nkeep(la, shared Hold(shared Acc(1))).a = v\nbump(la.h.a)'),
    'kept_map':   ('', 'var hs: [shared Hold] = [shared Hold(shared Acc(8))]\nvar qs = [shared Hold(shared Acc(1))].map(func(x: shared Hold) -> shared Hold {\n    hs.push(x)\n    return x\n})\n'
                   'qs[0].a = v\nbump(hs[1].a)'),
    'kept_local': (LAST, 'val la = shared Last(h)\nval k = func() -> shared Hold {\n    val z = shared Hold(shared Acc(1))\n    la.h = z\n    return z\n}\nk().a = v\nbump(la.h.a)'),
    'kept_and_returned': (LAST, 'val la = shared Last(h)\nval k = func() -> shared Hold {\n    val z = la.h\n    return z\n}\nk().a = v\nbump(k().a)'),
    'fresh_same': ('', FRESH_LOCAL + 'val q = k()\nq.a = v\nbump(q.a)'),
    # The result moves to another field after `init`.
    'moved_field': (MOVED, 'val o = shared Moved(' + R % 'h' + ')\no.move()\no.g.a = v\nbump(h.a)'),
    # A method of an interface stores one argument in another.
    'iface_argument': (ARGS, 'var s: Sets = S(1)\ns.st(h, v)\nbump(h.a)'),
    'iface_two':  (ARGS + NOT, 'var s: Sets = S(1)\ns.st(h, v)\nbump(h.a)'),
    'iface_through': (ARGS + 'func go2(var s: Sets, h: shared Hold, a: shared Acc) { s.st(h, a) }\n', 'var s: Sets = S(1)\ngo2(s, h, v)\nbump(h.a)'),
    'iface_result': (ARGS, K + 'var s: Sets = S(1)\ns.st(k(), v)\nbump(h.a)'),
    'iface_function': (ARGF, 'var s: Sets = S(1)\ns.st(' + R % 'h' + ', v)\nbump(h.a)'),
    'iface_function_local': (ARGF, K + 'var s: Sets = S(1)\ns.st(k, v)\nbump(h.a)'),
    'iface_list': (ARGL, 'var l = [shared Acc(1)]\nvar s: Sets = S(1)\ns.st(l, v)\nbump(l[l.len() - 1])'),
    'same_field': (PAIR, 'val p = shared Pair(shared Acc(1), shared Acc(2))\nval k = func() -> shared Pair { return p }\nk().c = v\nbump(p.c)'),
}
# `v` is the shared object in these too, and what is used is another one.
CLEAN = {
    'before':      ('', K + 'bump(h.a)\nk().a = v'),
    'other_field': (PAIR, 'val p = shared Pair(shared Acc(1), shared Acc(2))\nval k = func() -> shared Pair { return p }\nk().c = v\nbump(p.a)'),
    'beside_function': (TWICE, 'val o = shared Both(shared Acc(2), ' + R % 'h' + ')\no.c = v\nbump(h.a)'),
    'other_field_named': (PAIR, 'val p = shared Pair(shared Acc(1), shared Acc(2))\nval k = func() -> shared Pair { return p }\nval j = func() -> shared Pair { return k() }\nval q = j()\nq.c = v\nbump(p.a)'),
    'fresh':       ('', FRESH + 'k().a = v\nval r = k()\nbump(r.a)'),
    'fresh_named': ('', FRESH + 'val q = k()\nq.a = v\nval r = k()\nbump(r.a)'),
    'fresh_given': ('func st(g: func() -> shared Hold, a: shared Acc) { g().a = a }\n', FRESH + 'st(k, v)\nval r = k()\nbump(r.a)'),
    'fresh_loop':  ('', FRESH + 'for i in range(2) {\n    k().a = v\n    val r = k()\n    bump(r.a)\n}'),
    'fresh_local': ('', FRESH_LOCAL + 'k().a = v\nval r = k()\nbump(r.a)'),
    'fresh_local_named': ('', FRESH_LOCAL + 'val q = k()\nq.a = v\nbump(k().a)'),
    'other_argument': ('', 'val h2 = shared Hold(shared Acc(2))\nval k = func(x: shared Hold) -> shared Hold { return x }\nk(h).l.len()\nk(h2).a = v\nbump(h.a)'),
    'iface_other': (ARGS, 'val h2 = shared Hold(shared Acc(2))\nvar s: Sets = S(1)\ns.st(h2, v)\nbump(h.a)'),
    'iface_leaves': (NOT_ONLY, 'var s: Sets = N(1)\ns.st(h, v)\nbump(h.a)'),
    'only_given':  ('', 'val k = func(x: shared Acc) -> shared Hold { return h }\nk(v)\nbump(h.a)'),
}


def refused(name, place):
    """Correct programs that were refused before, whatever the store is: which
    function runs is not known in the task (E0380), or two objects of one type
    are not told apart in it."""
    way = name.split('.')[0]
    return way in ('late', 'field', 'list', 'made', 'made_now') or place == 'task' and (way == 'argument' or name == 'iface.back_init')


def pad(text, n=4):
    return '\n'.join(' ' * n + l if l else l for l in text.strip('\n').split('\n'))


def program(decls, code, value, use, place, kind):
    """`code` stores `v` in what `h` shares, `value` reads it back."""
    if value is None:
        code += '\nmatch p {\n    One(o) -> {\n' + pad(USES[use][1].replace('{V}', 'o.a'), 8) + '\n    }\n    else -> {}\n}'
        after = ''
    elif not value:
        after = ''
    else:
        after = USES[use][1].replace('{V}', value)
    v = {'race': 'b.a', 'own': 'shared Acc(3)', 'other': 'b.a'}[kind]
    head = 'val v = ' + v + '\nval h = shared Hold(shared Acc(1))\n'
    if kind == 'other':
        # The shared object is stored elsewhere, `h` gets one of its own.
        there = 'val k2 = ' + R % 'h2' + '\nk2().a = u' if place in ('callee', 'method', 'beside') else 'h2.a = u'
        head = 'val u = b.a\nval h2 = shared Hold(shared Acc(1))\n' + there + '\nval v = shared Acc(3)\nval h = shared Hold(shared Acc(1))\n'
    code = head + code + '\n' + after
    text = PRELUDE + decls
    if place == 'method':
        text += 'object Run {\n    val b: shared Hold\n    func go() {\n        val b = self.b\n' + pad(code, 8) + '\n    }\n}\n'
        code = 'var r = Run(b)\nr.go()'
    elif place in ('callee', 'beside'):
        text += 'func go(b: shared Hold) {\n' + pad(code) + '\n}\n'
        code = 'go(b)'
    if place == 'beside':
        body = 'val z = shared Acc(0)\nval b = shared Hold(z)\nval t = spawn("t") {\n    bump(z)\n    return 0\n}\n' + code + '\nawait t'
    else:
        text += 'func fire() { for i in range(20000) { cur.v += 1 } }\n'
        body = 'val b = shared Hold(cur)\nval t = spawn("t") {\n' + pad(code) + '\n    return 0\n}\nfire()\nawait t'
    return text + 'func main() {\n' + pad(body) + '\n}\n'


def stores():
    for way, (d1, before, place) in WAYS.items():
        for st, (d2, code, value) in STORES.items():
            if way == 'item' and st != 'callee':
                continue   # (an element of a temporary list is not written in place)
            yield f'{way}.{st}', d1 + d2, before + '\n' + code.replace('{P}', place), value
    for st, (d, value) in GIVEN.items():
        for give, (before, k) in GIVE.items():
            yield f'given_{give}.{st}', d, before + f'\nst({k}, v)', value
    for name, (d, code, value) in IFACE.items():
        yield f'iface.{name}', d, code, value


def cells_of():
    for name, decls, code, value in stores():
        for place in PLACES:
            for use in USES:
                if not value and use != 'bump' and value is not None:
                    continue
                if name == 'iface.matched' and place == 'task':
                    continue   # (E0377, for another reason)
                for kind in ('race', 'own', 'other'):
                    # (Beside a task what a call is given is compared by its type.)
                    if kind == 'other' and use != 'bump' or kind != 'race' and place == 'beside':
                        continue
                    yield kind, f'{name}.{place}.{use}', program(decls, code, value, use, place, kind)


def more():
    for name, (decls, code) in MORE.items():
        for kind in ('race', 'own'):
            yield kind, f'more.{name}.callee.bump', program(decls, code, '', 'bump', 'callee', kind)
    for name, (decls, code) in CLEAN.items():
        yield 'other', f'more.{name}.callee.bump', program(decls, code, '', 'bump', 'callee', 'race')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--modes', default='default,on,strict')
    ap.add_argument('--part', default='0/1', help='I/N: every Nth program, from the Ith')
    ap.add_argument('-k', default='')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    part, parts = map(int, a.part.split('/'))
    cells = [c for c in [*more(), *cells_of()] if a.k in f'{c[0]}.{c[1]}'][part::parts]
    tmp = a.keep or tempfile.mkdtemp(prefix='result_store_')
    os.makedirs(tmp, exist_ok=True)

    def one(c):
        kind, cell, text = c
        name = f'{kind}.{cell}'
        where = os.path.join(tmp, name)
        os.makedirs(where, exist_ok=True)
        path = os.path.join(where, 'p.iron')
        with open(path, 'w') as f:
            f.write(text)
        if a.tsan:
            env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0')
            exe = os.path.join(where, 'p')
            r = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', exe], cwd=where, env=env,
                               capture_output=True, text=True, timeout=300)
            if r.returncode:
                return [(False, name, 'build', r.stderr[-300:])]
            seen = False
            for _ in range(5 if kind == 'race' else 2):
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                seen = seen or 'data race' in r.stderr
            shutil.rmtree(where)
            return [(seen == (kind == 'race'), name, 'tsan', 'race' if seen else 'none')]
        out = []
        for mode in a.modes.split(','):
            cmd = [ironc, 'check', path] + ([] if mode == 'default' else [f'--borrow-check={mode}'])
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            codes = sorted({l[6:11] for l in (r.stdout + r.stderr).split('\n') if l.startswith('error[')})
            if kind == 'race' or refused(cell.rsplit('.', 2)[0], cell.split('.')[-2]):
                ok = r.returncode != 0 and bool(codes) and set(codes) <= {'E0379', 'E0380'}
            else:
                ok = r.returncode == 0
            out.append((ok, name, mode, ','.join(codes) or ('accepted' if r.returncode == 0 else f'rc {r.returncode}')))
        return out

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = [x for r in ex.map(one, cells) for x in r]
    wrong = 0
    for ok, name, mode, got in res:
        if a.list or not ok:
            print('ok  ' if ok else 'FAIL', name, f'[{mode}]', got)
        wrong += not ok
    print(f'result_store_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
