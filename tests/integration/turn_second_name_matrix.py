#!/usr/bin/env python3
"""The matrix of #2429: the turns of a parallel `for` write their own element
of a list and reach another turn's element by a second name of it.

    race    the second name is a closure, another handle to one `shared`
            object, a pointer, a view, or what a function value is given.
            An error in every mode, a build without the checker too.
    own     the near misses: another value, the turn's own element, another
            field, a read-only use of a view. Accepted without the checker.
    known   a race that a build without the checker still accepts.

Usage: turn_second_name_matrix.py IRONC [--jobs N] [--run]

`--run` builds every program with the thread sanitizer and says what it saw,
with a compiler that accepts the races: not a part of the test.
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

# `@` is the head of a parallel `for`: `--run` puts many rounds in each turn.
HEAD = '''object C {
    var xs: [Int]
    var ys: [Int]
    var fs: [Int; 8]
    init() {
        self.xs = [1, 2, 3, 4, 5, 6, 7, 8]
        self.ys = [1, 2, 3, 4, 5, 6, 7, 8]
        self.fs = [1, 2, 3, 4, 5, 6, 7, 8]
    }
    func run(o: shared C) { @ self.xs[i] = o.xs[0] + 1 } }
    func run_fixed(o: shared C) { @ self.fs[i] = o.fs[0] + 1 } }
    func run_own(o: shared C) { @ self.xs[i] = o.xs[i] + 1 } }
    func run_field(o: shared C) { @ self.xs[i] = o.ys[0] + 1 } }
    func run_len(o: shared C) { @ self.xs[i] = o.xs.len() } }
    func run_held(b: Hold) { @ self.xs[i] = b.c.xs[0] + 1 } }
    func hand(o: shared C) { self.run(o) }
    readonly func top2() -> Int { return self.xs[0] }
    func go(f: func() -> Int) { @ self.xs[i] = f() + 1 } }
    func peek_global() { @ self.xs[i] = first() + 1 } }
    func peek_other() { @ self.xs[i] = second() + 1 } }
    func by_method(d: D) { @ self.xs[i] = d.peek() + 1 } }
    func viewed(o: C) {
        val v = self.xs.view_mut()
        @ v[i] = o.xs[0] + 1 }
    }
}
object A {
    var fs: [Int; 8]
    var gs: [Int; 8]
    init() {
        self.fs = [1, 2, 3, 4, 5, 6, 7, 8]
        self.gs = [1, 2, 3, 4, 5, 6, 7, 8]
    }
    readonly func top() -> Int { return self.fs[0] }
    func go(f: func() -> Int) { @ self.fs[i] = f() + 1 } }
    func body() { }
}
object D {
    init() {}
    readonly func peek() -> Int { return first() }
}
object Look {
    val p: *C
    init(p: *C) { self.p = p }
}
object H {
    val cb: func(C) -> Void
    init(cb: func(C) -> Void) { self.cb = cb }
}
object Hold {
    var c: shared C
    var e: shared C
    init(c: shared C, e: shared C) {
        self.c = c
        self.e = e
    }
}
var a = A()
var g = C()
var g2 = C()
val s1 = shared C()
val s2 = s1
val s3 = shared C()
func first() -> Int { return g.xs[0] }
func second() -> Int { return g.ys[0] }
func rd(o: C) { @ g.xs[i] = o.xs[0] + 1 } }
func rd_own(o: C) { @ g.xs[i] = o.xs[i] + 1 } }
val held_rd = rd
func hands(o: C) { rd(o) }
func get() -> func(C) -> Void { return rd }
func apply(f: func(C) -> Void, o: C) { f(o) }
func apply2(f: func(C) -> Void, o: C) { apply(f, o) }
func spread(v: ViewMut[Int], r: View[Int]) { @ v[i] = r[0] + 1 } }
func spread_own(v: ViewMut[Int], r: View[Int]) { @ v[i] = r[i] + 1 } }
func call(f: func() -> Int) -> Int { return f() }
func poke(v: ViewMut[Int], k: Int, n: Int) { v[k] = n }
func sum(v: View[Int]) -> Int { return v[0] + v[1] }
func pick(v: ViewMut[Int]) -> ViewMut[Int] { return v }
func fresh() -> shared C { return shared C() }
func two(a: shared C, b: shared C) { a.run(b) }
func aim(a: ViewMut[Int], var w: ViewMut[Int]) { w = a }
func given() -> shared C { return s1 }
func first3() -> Int { return s1.xs[0] }
func first2() -> Int { return s2.xs[0] }
func firstv() -> Int {
    var v = g.ys.view()
    if g.ys[0] == 1 { v = g.xs.view() }
    return v[0]
}
object N {
    var xs: [Int]
    var kids: [shared N]
    init() {
        self.xs = [1, 2, 3, 4, 5, 6, 7, 8]
        self.kids = []
    }
    func kid() -> shared N { return self.kids[0] }
    func run(o: shared N) { @ self.xs[i] = o.xs[0] + 1 } }
    func run_first(ns: [shared N]) { @ self.xs[i] = ns[0].xs[0] + 1 } }
    func run_bound(ns: [shared N]) {
        @ val n = ns[0]
        self.xs[i] = n.xs[0] + 1 }
    }
    func run_loop(ns: [shared N]) { @ for n in ns { self.xs[i] = n.xs[0] + 1 } } }
    func run_view(r: View[Int]) { @ self.xs[i] = r[0] + 1 } }
    func feed(f: func(View[Int]) -> Void) { f(self.xs.view()) }
    static func made() -> shared N { return shared N() }
}
interface Peek { readonly func peek2() -> Int }
object ByG impl Peek {
    init() {}
    readonly func peek2() -> Int { return g.xs[0] }
}
object ByInit {
    var n: Int
    init() { self.n = g.xs[0] }
}
patch object Int {
    readonly func plus_first() -> Int { return self + g.xs[0] }
}
patch object C {
    func by_iface(p: Peek) { @ self.xs[i] = p.peek2() + 1 } }
    func by_init() { @ self.xs[i] = ByInit().n + 1 } }
    func by_patch() { @ self.xs[i] = i.plus_first() } }
}
func holds(q: shared N) -> func(View[Int]) -> Void { return func(r: View[Int]) { q.run_view(r) } }
func deep(n: shared N, k: Int) -> Int { return if_deep(n, k) }
func if_deep(n: shared N, k: Int) -> Int {
    if k == 0 { return n.xs[0] }
    return deep(n, k - 1)
}
var reg: [shared N] = []
func last() -> shared N { return reg[0] }
val first_held = first
val s_rd = func(o: shared C) { s1.run(o) }
func apply3(f: func(shared C) -> Void, o: shared C) { f(o) }
'''
MANY = ''.join(f'if xs[0] == {j + 100} {{ w = ys.view_mut() }}; ' for j in range(70))
CHAIN = 'val w0 = xs.view_mut(); ' + ''.join(f'val w{j + 1} = w{j}; ' for j in range(70))
TREE = 'val t = shared N(); val m = shared N(); t.kids.push(m); '

LISTS = 'var xs: [Int] = [1, 2, 3, 4, 5, 6, 7, 8]; var ys: [Int] = [1, 2, 3, 4, 5, 6, 7, 8]; '
VIEW = LISTS + 'val v = xs.view_mut(); '
SELF = 'SELF '
ARR = 'var fs: [Int;;8] = [1, 2, 3, 4, 5, 6, 7, 8]; var gs: [Int;;8] = [1, 2, 3, 4, 5, 6, 7, 8]; '
OBJ = 'var c = C(); '
SH = 'val h = shared C(); '
CUR = 'var tab: [shared C] = [];func cur() -> shared C { return tab[0] };'
PUT = SH + 'tab.push(h); '
PP = ('object Pp impl Peek {\n    val p: *C\n    init(p: *C) { self.p = p }\n'
      '    readonly func peek2() -> Int { return self.p.xs[0] }\n} | ')
DR = ('object Dr impl Peek {\n    init() {}\n    readonly func peek2() -> Int { return 1 }\n'
      '    drop { println("{g.xs[0]}") }\n}\n | ')
DECO = 'func deco(f: func() -> Int) -> func() -> Int {\n    return func() -> Int { return f() + 1 }\n}\n | '
RACE = {
    # 1. a closure made before the loop
    'closure': SELF + 'val f = func() -> Int { return self.fs[0] }; @ self.fs[i] = f() + 1 }',
    'closure_alias': ARR + 'val f = func() -> Int { return fs[0] }; val q = f; @ fs[i] = q() + 1 }',
    'closure_nested': SELF + 'val e = func() -> Int { return self.fs[0] }; val f = func() -> Int { return e() }; @ self.fs[i] = f() + 1 }',
    'closure_index': SELF + 'val f = func(k: Int) -> Int { return self.fs[k] }; @ self.fs[i] = f(0) + 1 }',
    'closure_loop': SELF + 'val f = func() -> Int { var n = 0; for x in self.fs { n = n + x }; return n }; @ self.fs[i] = f() % 5 }',
    'closure_method': SELF + 'val f = func() -> Int { return self.top() }; @ self.fs[i] = f() + 1 }',
    'closure_array': ARR + 'val f = func() -> Int { return fs[0] }; @ fs[i] = f() + 1 }',
    'closure_argument': ARR + 'val f = func() -> Int { return fs[0] }; @ fs[i] = call(f) + 1 }',
    'closure_given': 'g.go(func() -> Int { return g.xs[0] })',
    'closure_given_name': SELF + 'val f = func() -> Int { return self.fs[0] }; self.go(f)',
    'function_given': 'g.go(first)',
    'function_run': 'g.peek_global()',
    'function_by_method': 'g.by_method(D())',
    # 2. two handles to one object
    'handles': SH + 'val k = h; h.run(k)',
    'handles_fixed': SH + 'val k = h; h.run_fixed(k)',
    'handles_other_way': SH + 'val k = h; k.run(h)',
    'handles_three': SH + 'val k = h; val m = k; h.run(m)',
    'handles_var': SH + 'var k = shared C(); k = h; h.run(k)',
    'handles_copy': SH + 'h.run(h.copy())',
    'handles_copied': SH + 'val k = h.copy(); h.run(k)',
    'handles_handed': SH + 'val k = h; h.hand(k)',
    'handles_two': SH + 'val k = h; two(h, k)',
    'handles_list': SH + 'val hs = [h, h]; hs[0].run(hs[1])',
    'handles_list_param': 'func pair(hs: [shared C]) { hs[0].run(hs[1]) } | ' + SH + 'pair([h, h])',
    'handles_list_loop': SH + 'val hs = [h, h]; for k in hs { h.run(k) }',
    'handles_field': SH + 'val b = Hold(h, h); b.c.run(b.e)',
    'handles_globals': 's1.run(s2)',
    'handles_global_local': 'val k = s1; k.run(s2)',
    # 3. a pointer
    'handles_lambda': SH + 'val f = func(o: shared C) { h.run(o) }; f(h)',
    'handles_optional': SH + 'val m: shared C? = h; if m != null { h.run(m) }',
    'handles_weak': SH + 'val w = h.weak(); val k = w.shared(); if k != null { h.run(k) }',
    'handles_in_object': SH + 'val b = Hold(h, h); h.run_held(b)',
    'pointer_in_field': OBJ + 'val b = Look(c); @ c.xs[i] = b.p.xs[0] + 1 }',
    'pointer_behind_handle': OBJ + 'val b = shared Look(c); @ c.xs[i] = b.p.xs[0] + 1 }',
    'pointer': OBJ + 'val p: *C = c; @ c.xs[i] = p.xs[0] + 1 }',
    # 4. a function value
    'value_val': 'val f = rd; f(g)',
    'value_var': 'var f = rd; f(g)',
    'value_apply': 'apply(rd, g)',
    'value_apply_twice': 'apply2(rd, g)',
    'value_apply_name': 'val f = rd; apply(f, g)',
    'value_apply_lambda': 'apply(func(o: C) { rd(o) }, g)',
    'value_apply_hands': 'apply(hands, g)',
    'value_list': 'val fs: [func(C) -> Void] = [rd]; fs[0](g)',
    'value_list_push': 'var fs: [func(C) -> Void] = []; fs.push(rd); fs[0](g)',
    'value_list_loop': 'val fs: [func(C) -> Void] = [rd]; for f in fs { f(g) }',
    'value_field': 'val b = H(rd); b.cb(g)',
    'value_global': 'held_rd(g)',
    'value_map': 'var m: Map[String, func(C) -> Void] = Map(); m.put("a", rd); val f = m.get("a"); if f != null { f(g) }',
    'value_returned': 'val f = get(); f(g)',
    'value_lambda': 'val f = func(o: C) { rd(o) }; f(g)',
    # 5. a writable view, made before the loop
    'view_given': VIEW + '@ poke(v, 0, i) }',
    'view_given_part': VIEW + '@ poke(v.slice(0, 2), 0, i) }',
    'view_fill': VIEW + '@ v.fill(i) }',
    'view_copy_from': VIEW + 'val w = ys.view(); @ v.copy_from(w) }',
    'view_slice': VIEW + '@ v.slice(0, 2)[0] = i }',
    'view_in_task': VIEW + '@ val t = spawn("t") { v[0] = i }; await t }',
    'view_given_in_task': VIEW + '@ val t = spawn("t") { poke(v, 0, i) }; await t }',
    'view_var': VIEW + 'var w = ys.view_mut(); w = xs.view_mut(); @ w[i] = xs[0] + 1 }',
    'view_bound': VIEW + '@ val w = v; w[0] = i }',
    'view_and_list': VIEW + '@ v[i] = xs[0] + 1 }',
    'view_of_view': VIEW + 'val w = v; @ v[i] = w[0] + 1 }',
    'view_picked': LISTS + 'val v = pick(xs.view_mut()); @ v[i] = xs[0] + 1 }',
    'view_of_receiver': 'g.viewed(g)',
    'view_aimed': LISTS + 'var w = ys.view_mut(); aim(xs.view_mut(), w); @ w[i] = xs[0] + 1 }',
    'view_many': LISTS + 'var w = ys.view_mut(); ' + MANY + 'w = xs.view_mut(); @ w[i] = xs[0] + 1 }',
    'view_chain': LISTS + CHAIN + '@ w70[i] = xs[0] + 1 }',
    'view_shorter': VIEW + 'var w = v; w = w.slice(0, 8); @ w[i] = xs[0] + 1 }',
    'view_swapped': LISTS + 'var v = xs.view_mut(); var w = ys.view_mut(); val t = v; v = w; w = t; @ v[i] = ys[0] + 1 }',
    'view_of_global': 'val v = g.xs.view_mut(); @ v[i] = first() + 1 }',
    'function_var_view': 'g.go(firstv)',
    # 4. a handle that a call gives, or a step from itself
    'result_given': 's1.run(given())',
    'result_receiver': 'given().run(s1)',
    'result_method': TREE + 't.kid().run(m)',
    'result_both': TREE + 't.kid().run(t.kid())',
    'result_bound': TREE + 'val n = t.kid(); n.run(m)',
    'result_stepped': TREE + 'var n = t; n = n.kid(); n.run(m)',
    'result_popped': SH + 'var hs = [h]; h.run(hs.pop())',
    'result_reader': 'given().go(first3)',
    'result_reader_body': 'val n = given(); @ n.xs[i] = first3() + 1 }',
    'global_reader_body': '@ s1.xs[i] = first2() + 1 }',
    # 5. a value built in the argument, a handle bound in the turn
    'literal_given': 'val h = shared N(); h.run_first([h])',
    'literal_bound': 'val h = shared N(); val hs = [h]; h.run_bound(hs)',
    'literal_loop': 'val h = shared N(); val hs = [h]; h.run_loop(hs)',
    'object_given': SH + 'h.run_held(Hold(h, h))',
    # 6. a handle that is kept where only its own function sees it
    'sole_in_lambda': 'val h = shared N(); reg.push(h); val f = func() { h.run(last()) }; f()',
    'sole_in_factory': 'val h = shared N(); h.feed(holds(h))',
    # 7. a function that nothing in view shows
    'hidden_var': 'var f = first; f = second; f = first; g.go(f)',
    'hidden_list': 'val l = [first]; g.go(l[0])',
    'hidden_loop': 'val l = [first]; for f in l { g.go(f) }',
    'hidden_global': 'g.go(first_held)',
    'hidden_body': 'val l = [first]; @ g.xs[i] = l[0]() + 1 }',
    'hidden_apply': 'var f = s_rd; apply3(f, s1)',
    'hidden_apply_list': 'val l = [s_rd]; apply3(l[0], s1)',
    # 8. code the turns run that is no method of an object
    'run_iface': 'g.by_iface(ByG())',
    'run_init': 'g.by_init()',
    'run_patch': 'g.by_patch()',
    'view_simd': 'var fl: [Float32] = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]; val v = fl.view_mut(); val q = Simd[Float32, 4].splat(3.0); @ q.store(v, 0) }',
    'walked': TREE + 'var n = t; while n.kids.len() > 0 { n = n.kids[0] }; n.run(m)',
    'view_two': VIEW + 'spread(v, xs.view())',
    # 9. what a call gives, given whole, or hidden in a value
    'call_place': CUR + 'patch object C { func go2() { @ self.xs[i] = cur().xs[0] + 1 } } } | ' + PUT + 'h.go2()',
    'call_method': CUR + 'patch object C { func go2() { @ self.xs[i] = cur().top2() + 1 } } } | ' + PUT + 'h.go2()',
    'call_in_function': CUR + 'func rdc() -> Int { return cur().xs[0] } | ' + PUT + '@ h.xs[i] = rdc() + 1 }',
    'map_place': 'var ht: Map[Int, shared C] = Map() | ' + SH +
                 'ht.put(0, h); @ val q = ht.get(0); if q != null { h.xs[i] = q.top2() + 1 } }',
    'whole_receiver': 'patch object C { func go2(o: shared C) { @ self.xs[i] = o.top2() + 1 } } } | ' + SH +
                      'val k = h; h.go2(k)',
    'whole_argument': 'func topof(o: shared C) -> Int { return o.xs[0] };'
                      'patch object C { func go2(o: shared C) { @ self.xs[i] = topof(o) + 1 } } } | ' + SH +
                      'val k = h; h.go2(k)',
    'whole_holder': 'patch object Hold { readonly func topc() -> Int { return self.c.xs[0] } };'
                    'patch object C { func go2(b: Hold) { @ self.xs[i] = b.topc() + 1 } } } | ' + SH +
                    'val b = Hold(h, h); h.go2(b)',
    'getter_function': 'patch object C { func go2(t: [func() -> Int]) { @ self.xs[i] = call(t.get(0)) + 1 } } } | '
                       'val t = [first]; g.go2(t)',
    'global_iface': 'val p: Peek = ByG(); @ g.xs[i] = p.peek2() + 1 }',
    'global_table': 'var table: [func() -> Int] = [first, second];func via(k: Int) -> Int { return table[k]() } | '
                    '@ g.xs[i] = via(0) + 1 }',
    'global_given_back': 'func pickf(k: Int) -> func() -> Int {\n    if k == 0 { return first }\n    return second\n}\n'
                         'func via(k: Int) -> Int {\n    val f = pickf(k)\n    return f()\n} | '
                         '@ g.xs[i] = via(0) + 1 }',
    'pointer_closure': 'func mkp(p: *C) -> func() -> Int { return func() -> Int { return p.xs[0] } } | g.go(mkp(g))',
    'pointer_iface': PP + OBJ + 'c.by_iface(Pp(c))',
    # 10. code that runs by itself, what a lock hides, and a handle or a function kept out of sight
    'lock_after': 'val m = Mutex(0); @ g.xs[i] = first() + 1; val q = m.lock(); q.set(i) }',
    'unseen_call': 'var fl = [second]; @ g.xs[i] = first() + 1; val z = fl[0]() }',
    'drop_block': DR[:-3] + 'patch object C { func go2() { @ val q = Dr(); self.xs[i] = 1 } } } | g.go2()',
    'drop_iface': DR[:-3] + 'func mkn() -> Peek { return Dr() };patch object C { func go2() { @ val q = mkn(); '
                  'self.xs[i] = 1 } } } | g.go2()',
    'drop_of_field': 'object Dh {\n    val c: shared C\n    init(c: shared C) { self.c = c }\n'
                     '    drop { println("{self.c.xs[0]}") }\n}\n'
                     'patch object C { func go2(d: Dh) { @ var l = [d]; l.clear(); self.xs[i] = 1 } } } | ' + SH +
                     'h.go2(Dh(h))',
    'copy_block': 'object Cp {\n    var n: Int\n    init() { self.n = 0 }\n    copy { self.n = g.xs[0] }\n    drop { }\n}\n'
                  'patch object C { func go2(t: Cp) { @ val q = t; self.xs[i] = 1 } } } | g.go2(Cp())',
    'decorated': DECO + 'val w = deco(first); @ g.xs[i] = w() + 1 }',
    'decorated_given': DECO + 'g.go(deco(first))',
    'decorated_through': 'func deco(f: func() -> Int) -> func() -> Int {\n    return func() -> Int { return call(f) }\n}\n | '
                         'g.go(deco(first))',
    'sent': SH + 'val ch = Channel[shared C](8); ch.send(h); h.run(ch.recv())',
    'put_in_lock': SH + 'val m = Mutex(shared C()); val q = m.lock(); q.set(h); h.run(q.get())',
    'tried': 'func tp() -> Result[shared C, String] { return Result.Ok(s1) }\n'
             'func tq() -> Result[Int, String] {\n    s1.run(try tp())\n    return Result.Ok(1)\n} | val r = tq()',
    'pointer_global': 'var gl: [Look] = [];func hp() -> Int { return gl[0].p.xs[0] } | '
                      'gl.push(Look(g)); @ g.xs[i] = hp() + 1 }',
    'pointer_global_method': 'patch object Look { readonly func f0() -> Int { return self.p.xs[0] } }\n'
                             'var gl: [Look] = [];func hp() -> Int { return gl[0].f0() } | '
                             'gl.push(Look(g)); @ g.xs[i] = hp() + 1 }',
}
PEEKS = ('interface Peeks { readonly func peeks() -> Int }\nobject ByYs impl Peeks {\n    init() { }\n'
         '    readonly func peeks() -> Int { return g.ys[0] }\n}')
OWN = {
    'closure_other_array': SELF + 'val f = func() -> Int { return self.gs[0] }; @ self.fs[i] = f() + 1 }',
    'closure_other_object': ARR + 'val f = func() -> Int { return gs[0] }; @ fs[i] = f() + 1 }',
    'closure_plain': ARR + 'val f = func(k: Int) -> Int { return k * 2 }; @ fs[i] = f(i) }',
    'closure_len': SELF + 'val f = func() -> Int { return self.fs.len() }; @ self.fs[i] = f() }',
    'closure_not_run': ARR + 'val f = func() -> Int { return fs[0] }; @ fs[i] = i }; val n = f()',
    'closure_given_other': 'g2.go(func() -> Int { return g.xs[0] })',
    'function_given_other': 'g2.go(first)',
    'function_run_other': 'g2.peek_global()',
    'function_other_field': 'g.peek_other()',
    'handles_new': SH + 'val k = shared C(); h.run(k)',
    'handles_made': SH + 'val k = fresh(); h.run(k)',
    'handles_made_two': 'val h = fresh(); val k = fresh(); two(h, k)',
    'handles_own': SH + 'val k = h; h.run_own(k)',
    'handles_other_field': SH + 'val k = h; h.run_field(k)',
    'handles_len': SH + 'val k = h; h.run_len(k)',
    'handles_held_other': SH + 'val e = shared C(); val b = Hold(e, e); h.run_held(b)',
    'handles_lambda_other': SH + 'val e = shared C(); val f = func(o: shared C) { h.run(o) }; f(e)',
    'handles_global_new': 's1.run(s3)',
    'value_other': 'apply(rd, g2)',
    'value_other_new': 'val f = rd; f(C())',
    'value_own': 'apply(rd_own, g)',
    'value_field_other': 'val b = H(rd); b.cb(g2)',
    'value_two_functions': 'apply(rd, g2); apply(rd_own, g)',
    'view_own': VIEW + '@ v[i] = i }',
    'view_own_read': VIEW + '@ v[i] = v[i] + 1 }',
    'view_read': VIEW + '@ val n = v[0] + v.len() + sum(v.as_view()) }',
    'view_read_given': VIEW + '@ val n = sum(v) }',
    'view_other': VIEW + '@ v[i] = ys[0] + 1 }',
    'view_other_view': VIEW + 'val w = ys.view(); @ v[i] = w[0] + 1 }',
    'view_iterated': VIEW + '@ var n = 0; for x in v { n = n + x } }',
    'view_own_in_task': VIEW + '@ val t = spawn("t") { v[i] = i }; await t }',
    'view_of_row': 'var m = [[1, 2], [3, 4], [5, 6], [7, 8], [1, 2], [3, 4], [5, 6], [7, 8]]; @ val row = m[i].view_mut(); row[0] = i; row[1] = row[0] }',
    'view_locked': VIEW + 'val m = Mutex(0); for i in range(8) parallel { val q = m.lock(); poke(v, 0, i); q.set(1) }',
    'view_part_of_turn': VIEW + 'for i in range(4) parallel { val r = v.slice(i * 2, i * 2 + 2); r[0] = i; r[1] = i }',
    'view_two_other': VIEW + 'spread(v, ys.view())',
    'view_two_own': VIEW + 'spread_own(v, ys.view())',
    'view_of_other': 'g2.viewed(g)',
    'view_aimed_other': LISTS + 'var w = ys.view_mut(); aim(ys.view_mut(), w); @ w[i] = xs[0] + 1 }',
    'view_shorter_other': LISTS + 'var w = ys.view_mut(); while w.len() > 8 { w = w.slice(1, w.len()) }; @ w[i] = xs[0] + 1 }',
    'view_swapped_own': LISTS + 'var v = xs.view_mut(); var w = ys.view_mut(); val t = v; v = w; w = t; @ v[i] = w[i] + 1 }',
    'view_of_global_other': 'val v = g.xs.view_mut(); @ v[i] = second() + 1 }',
    'result_fresh': 's1.run(fresh())',
    'result_fresh_receiver': 'fresh().run(s1)',
    'result_fresh_reader': 'val n = fresh(); n.go(first3)',
    'literal_fresh': 'val h = shared N(); h.run_first([shared N()])',
    'result_static': 'val h = N.made(); val k = N.made(); h.run(k)',
    'recursive_reader': 'val h = shared N(); val k = shared N(); val n = deep(h, 3) + deep(k, 3); h.run(k)',
    'sole_vars': 'var h = shared N(); h = shared N(); val k = shared N(); h.run(k)',
    'hidden_global_other': 's_rd(s3)',
    'hidden_other': 'val l = [second]; g.go(l[0])',
    'view_len_sliced': VIEW + 'val w = v.slice(1, 8); for i in range(7) parallel { w[i] = v.len() }',
    'view_simd_load': 'var fl: [Float32] = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]; val v = fl.view(); @ val q = Simd[Float32, 4].load(v, 0) }',
    'run_iface_other': 'g2.by_iface(ByG())',
    'run_init_other': 'g2.by_init()',
    'walked_own': TREE + 'var n = t; while n.kids.len() > 0 { n = n.kids[0] }; @ n.xs[i] = n.xs[i] + 1 }',
    'call_place_other': CUR + 'patch object C { func go2() { @ self.xs[i] = cur().ys[0] + 1 } } } | ' + PUT + 'h.go2()',
    'whole_receiver_other': 'patch object C { func go2(o: shared N) { @ self.xs[i] = o.kids.len() } } } | ' + SH +
                            'h.go2(shared N())',
    'whole_new': 'patch object C { func go2(o: shared C) { @ self.xs[i] = o.top2() + 1 } } } | ' + SH +
                 'h.go2(shared C())',
    'getter_function_other': 'patch object C { func go2(t: [func() -> Int]) { @ self.xs[i] = call(t.get(0)) + 1 } } } | '
                             'val t = [second]; g.go2(t)',
    'global_table_other': 'var table: [func() -> Int] = [second];func via(k: Int) -> Int { return table[k]() } | '
                          '@ g.xs[i] = via(0) + 1 }',
    'view_slice_read': VIEW + 'var out = [0, 0, 0, 0, 0, 0, 0, 0]; @ out[i] = v.slice(0, 2)[0] + v.slice(0, 2).len() }',
    'view_simd_store': 'var fl: [Float32] = [1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0]; val v = fl.view_mut(); '
                       'for i in range(2) parallel { val q = Simd[Float32, 4].load(v, i * 4); q.store(v, i * 4) }',
    'lock_whole_turn': 'val m = Mutex(0); @ val q = m.lock(); g.xs[i] = first() + 1; q.set(i) }',
    'lock_after_other': 'val m = Mutex(0); @ g.xs[i] = second() + 1; val q = m.lock(); q.set(i) }',
    'lock_before_other': 'val m = Mutex(0); @ if true { val q = m.lock(); q.set(i) }; g.xs[i] = second() + 1 }',
    'channel_after_other': 'val ch = Channel[Int](8); @ g.xs[i] = second() + 1; ch.send(i) }',
    'iface_method_other': PEEKS + ' | val p: Peeks = ByYs(); @ g.xs[i] = p.peeks() + 1 }',
    'iface_global_other': PEEKS + '\nval PY: Peeks = ByYs() | @ g.xs[i] = PY.peeks() + 1 }',
    'drop_block_other': DR + '@ val q = Dr(); g2.xs[i] = 1 }',
    'decorated_other': DECO + 'val w = deco(second); @ g.xs[i] = w() + 1 }',
    'sent_other': SH + 'val k = shared C(); val ch = Channel[Int](8); ch.send(h.xs[0]); h.run(k)',
    'tried_new': 'func tp() -> Result[shared C, String] { return Result.Ok(shared C()) }\n'
                 'func tq() -> Result[Int, String] {\n    val k = try tp()\n    @ k.xs[i] = k.ys[0] }\n'
                 '    return Result.Ok(1)\n} | val r = tq()',
    'pointer_global_other': 'var gl: [Look] = [];func hp() -> Int { return gl[0].p.xs[0] } | '
                            'val l: [Int] = [1]; var out = [0, 0, 0, 0, 0, 0, 0, 0]; gl.push(Look(g)); @ out[i] = hp() }',
}
KNOWN = {
    # #3800: where the part starts is computed by the turn: not told from its own
    'view_part_computed': VIEW + '@ val r = v.slice(i % 2, 3); r[0] = i }',
}


def program(stmts, rounds):
    # `SELF`: the statements are those of a method, called on a global
    of_self = stmts.startswith(SELF)
    if of_self:
        stmts = stmts[len(SELF):]
    more, _, stmts = stmts.rpartition(' | ')
    lines = '\n'.join('    ' + s for s in stmts.split('; '))
    head = HEAD
    if of_self:
        head = HEAD.replace('func body() { }', 'func body() {\n' + lines + '\n    }')
        lines = '    a.body()'
    text = head + more.replace('; ', '\n').replace('};', '}\n').replace('];func', ']\nfunc') + '\nfunc main() {\n' + lines + '\n    println("done")\n}\n'
    text = text.replace(';;', '; ')
    at = 0
    while (k := text.find('@', at)) >= 0:
        # to the brace that closes the loop
        end, depth = k, 1
        while depth:
            end += 1
            depth += {'{': 1, '}': -1}.get(text[end], 0)
        head, tail = ('for i in range(8) parallel {', '}')
        if rounds:
            head, tail = head + ' for rnd in range(20000) {', '} }'
        text = text[:k] + head + text[k + 1:end] + tail + text[end + 1:]
        at = k + 1
    return text


def cells():
    for kind, table in (('race', RACE), ('own', OWN), ('known', KNOWN)):
        for name, stmts in table.items():
            yield kind, name, stmts


def run(args, **more):
    p = subprocess.run(args, capture_output=True, text=True, errors='replace', timeout=600, **more)
    return p.returncode, p.stdout + p.stderr


def one(tool, work, cell, sanitize):
    kind, name, stmts = cell
    path = os.path.join(work, f'{kind}_{name}.iron')
    with open(path, 'w', encoding='utf-8') as f:
        f.write(program(stmts, sanitize))
    if sanitize:
        exe = path[:-5]
        code, out = run([tool, 'build', '--borrow-check=off', path, '-o', exe],
                        env=dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O1'))
        if code:
            return [f'{kind} {name}: not built: {[x for x in out.splitlines() if "error" in x][:1] or out[:200]}']
        env = dict(os.environ, TSAN_OPTIONS='exitcode=0')
        for _ in range(6):
            code, out = run([exe], env=env)
            if 'ThreadSanitizer: data race' in out:
                return [f'{kind} {name}: a race']
            if code:
                return [f'{kind} {name}: stops: {out.strip().splitlines()[:1]}']
        return [f'{kind} {name}: no report']
    bad = []
    for mode in ('off', 'on', 'strict') if kind == 'race' else ('off',):
        code, out = run([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, path])
        errors = [x for x in out.split('\n') if x.startswith('error')]
        if kind != 'race':
            if code or errors:
                bad.append(f'{kind} {name} ({mode}): refused: {errors or out[-300:]}')
        elif code == 0 or not any(re.match(r'error\[E0(208|379)\]', e) for e in errors) or (
                mode == 'off' and not all(re.match(r'error\[E0(208|379)\]', e) for e in errors)):
            bad.append(f'{kind} {name} ({mode}): not refused with E0208 or E0379: {errors or code}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--run', action='store_true')
    ap.add_argument('--part', default='1/1', metavar='K/N', help='every Nth program, from the Kth')
    a = ap.parse_args()
    k, n = map(int, a.part.split('/'))
    todo = list(cells())[k - 1::n]
    with tempfile.TemporaryDirectory() as work, concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        said = [x for r in pool.map(lambda c: one(os.path.abspath(a.ironc), work, c, a.run), todo) for x in r]
    print('\n'.join(said))
    if a.run:
        return 0
    if said:
        print(f'turn_second_name_matrix: {len(said)} wrong answers')
        return 1
    print(f'turn_second_name_matrix OK: {len(todo)} programs')
    return 0


if __name__ == '__main__':
    sys.exit(main())
