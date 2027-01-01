#!/usr/bin/env python3
"""A value a task was lent under one name and its owner uses under another (#3494).

    lent_names_matrix.py IRONC [--jobs N] [--tsan]

RACES: ways to lend by ways to write. Each is a data race and must be
refused with E0379, with names from the program in the message, under
--borrow-check=on, under strict, and in a function marked `//iron:borrow`
with the checker off. NEAR: the correct neighbours of each, accepted in the
three. `--tsan` also builds every program with the checker off and the
thread sanitizer and runs it three times, a race that is not reported up to
twelve times: a race must be reported for each of RACES but the few of
QUIET, and for none of NEAR.
"""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object Board {
    var xs: [Int]
    var n: Int
    init() {
        self.xs = [0, 0, 0, 0]
        self.n = 0
    }
    func poke(k: Int) { self.xs[0] = k }
    func bump(k: Int) { self.n = k }
    readonly func peek() -> Int { return self.xs[0] }
}
object Outer {
    var b: Board
    var c: Board
    init() {
        self.b = Board()
        self.c = Board()
    }
}
object Ref {
    val p: *Board
    readonly func get() -> Int { return self.p.n }
}
'''
G = 'var G: Board = Board()\n'


def task(expr, t='t'):
    return (f'    val {t} = spawn("{t}") {{\n        var acc = 0\n        for k in range(1000) {{ {expr} }}\n'
            '        println("{acc >= 0}")\n    }\n')


def reads(place, t='t'):
    return task(f'acc += {place}', t)


def loop(stmt):
    return f'    for k in range(1000) {{ {stmt} }}\n'


WAIT = '    await t\n'
A = '    var a = Board()\n'
P = A + '    val p: *Board = a\n'
# A global handle, and a function that writes its object by the global's name.
CELL = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    func bump() { self.v += 1 }
}
object Keep {
    var c: shared Cell
    init(c: shared Cell) { self.c = c }
}
val S = shared Cell(0)
func put(k: Int) { S.v = k }
'''
SH = '    val h = shared Outer()\n    val p: *Board = h.b\n'
V = '    var xs = [1, 2, 3]\n    val v = xs.view_mut()\n'
PUT = 'func put(w: ViewMut[Int], k: Int) { w[0] = k }\n'
HALF = 'func half(w: ViewMut[Int]) -> ViewMut[Int] { return w.slice(0, 2) }\n'
CUT = ('object Cut {\n    val n: Int\n    init() { self.n = 1 }\n'
       '    func half(w: ViewMut[Int]) -> ViewMut[Int] { return w.slice(0, 2) }\n}\n')
EAT = ('interface Eat { func eat(w: ViewMut[Int], k: Int) }\n'
       'object One impl Eat { func eat(w: ViewMut[Int], k: Int) { w[0] = k } }\n'
       'object Two impl Eat { func eat(w: ViewMut[Int], k: Int) { w[0] = k + 1 } }\n')
ROWS = '    var rows: [[Int]] = [[1, 2], [3, 4]]\n'


def fn(sig, body):
    return f'func {sig} {{\n{body}}}\n'


# name: (declarations, body of main, words the message must have)
RACES = {
    # a checked pointer, by what the owner does
    'pointer_field': ('', P + reads('p.n') + loop('a.n = k') + WAIT, ['`a` is written', '`p`', '`t`']),
    'pointer_element': ('', P + reads('p.xs[0]') + loop('a.xs[0] = k') + WAIT, ['`a`', '`p`']),
    'pointer_whole': ('', P + reads('p.n') + loop('a = Board()') + WAIT, ['`a`', '`p`']),
    'pointer_push': ('', P + reads('p.xs.len()') + loop('a.xs.push(k)') + WAIT, ['`a`', '`p`']),
    'pointer_method': ('', P + reads('p.peek()') + loop('a.poke(k)') + WAIT, ['`a`', '`p`']),
    'pointer_var_argument': ('func put(var b: Board, k: Int) { b.n = k }\n',
                             P + reads('p.n') + loop('put(a, k)') + WAIT, ['`a`', '`p`']),
    'pointer_global': (G, '    val p: *Board = G\n' + reads('p.n') + loop('G.n = k') + WAIT, ['`G`', '`p`']),
    'pointer_global_callee': (G + 'func put(k: Int) { G.n = k }\n',
                              '    val p: *Board = G\n' + reads('p.n') + loop('put(k)') + WAIT, ['`G`', '`p`']),
    # by how the pointer is kept
    'pointer_copied': ('', P + '    val q = p\n' + reads('q.n') + loop('a.n = k') + WAIT, ['`a`', '`q`']),
    'pointer_in_object': ('', A + '    val r = Ref(a)\n' + reads('r.p.n') + loop('a.n = k') + WAIT, ['`a`', '`r`']),
    'pointer_in_object_method': ('', A + '    val r = Ref(a)\n' + reads('r.get()') + loop('a.n = k') + WAIT,
                                 ['`a`', '`r`']),
    'pointer_in_list': ('', A + '    val ps: [*Board] = [a]\n' + reads('ps[0].n') + loop('a.n = k') + WAIT,
                        ['`a`', '`ps`']),
    'pointer_assigned': ('', A + '    var b = Board()\n    var p: *Board = b\n    if b.n == 0 { p = a }\n' +
                         reads('p.n') + loop('a.n = k') + WAIT, ['`a`', '`p`']),
    'pointer_returned': ('func same(q: *Board) -> *Board { return q }\n',
                         A + '    val p = same(a)\n' + reads('p.n') + loop('a.n = k') + WAIT, ['`a`', '`p`']),
    'pointer_to_part': ('', '    var o = Outer()\n    val p: *Board = o.b\n' + reads('p.n') + loop('o.b.n = k') + WAIT,
                        ['`o`', '`p`']),
    'pointer_to_part_whole': ('', '    var o = Outer()\n    val p: *Board = o.b\n' + reads('p.n') +
                              loop('o = Outer()') + WAIT, ['`o`', '`p`']),
    'pointer_parameter': (fn('work(q: *Board, var b: Board)', reads('q.n') + loop('b.n = k') + WAIT),
                          A + '    work(a, a)\n', ['`q`', '`b`', '`a`', '`work`']),
    'pointer_in_global': (G + 'val GP: *Board = G\nval GR: Ref = Ref(G)\n' +
                          fn('work(var b: Board)', reads('GR.p.n') + loop('b.n = k') + WAIT),
                          reads('GP.n') + loop('G.n = k') + WAIT + '    work(G)\n', ['`G`', '`GP`']),
    'pointer_from_callee': (G + 'func make() -> Ref { return Ref(G) }\n',
                            '    val r = make()\n' + reads('r.p.n') + loop('G.n = k') + WAIT, ['`G`', '`r`']),
    'pointer_in_payload': ('enum E { S(*Board), N }\n', A + '    val e = E.S(a)\n    match e {\n        E.S(p) -> {\n' +
                           reads('p.n') + loop('a.n = k') + WAIT + '        }\n        E.N -> println("n")\n    }\n',
                           ['`a`', '`p`']),
    'pointer_view_write': ('', P + '    val v = a.xs.view_mut()\n' + reads('p.xs[0]') + loop('v[0] = k') + WAIT,
                           ['`v`', '`p`']),
    # a view taken before the task, by what is done through it (#2440)
    'view_element': ('', V + reads('xs[0]') + loop('v[0] = k') + WAIT, ['`v` is written', '`xs`', '`t`']),
    'view_fill': ('', V + reads('xs[0]') + loop('v.fill(k)') + WAIT, ['`v` is written', '`xs`', '`t`']),
    'view_copy_from': ('', V + '    val o = [7, 8, 9]\n' + reads('xs[0]') + loop('v.copy_from(o.view())') + WAIT,
                       ['`v`', '`xs`']),
    'view_slice_fill': ('', V + reads('xs[0]') + loop('v.slice(0, 2).fill(k)') + WAIT, ['`v`', '`xs`']),
    'view_argument': (PUT, V + reads('xs[0]') + loop('put(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_slice': (PUT, V + reads('xs[0]') + loop('put(v.slice(0, 2), k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_deep': (PUT + 'func mid(w: ViewMut[Int], k: Int) { put(w, k) }\n',
                           V + reads('xs[0]') + loop('mid(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_value': (PUT, V + '    val f = put\n' + reads('xs[0]') + loop('f(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_parameter': (PUT + 'func run(f: func(ViewMut[Int], Int) -> Void, w: ViewMut[Int], k: Int) '
                                '{ f(w, k) }\n', V + reads('xs[0]') + loop('run(put, v, k)') + WAIT,
                                ['`v`', '`xs`']),
    'view_argument_interface': (EAT, V + '    var e: Eat = One()\n    if xs[1] == 9 { e = Two() }\n' +
                                reads('xs[0]') + loop('e.eat(v, k)') + WAIT, ['`v`', '`xs`']),
    # (the body the interface has reads, that of an implementation writes)
    'view_argument_default': ('interface Eat {\n    func eat(w: ViewMut[Int], k: Int) { println("{w[0] >= k}") }\n'
                              '}\nobject One impl Eat { }\n'
                              'object Two impl Eat { func eat(w: ViewMut[Int], k: Int) { w[0] = k } }\n',
                              V + '    var e: Eat = One()\n    if xs[1] == 2 { e = Two() }\n' + reads('xs[0]') +
                              loop('e.eat(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_kept': ('func swap(w: ViewMut[Int], k: Int) {\n    println("{w[0] >= 0}")\n    val u = w\n'
                           '    u[0] = k\n}\n', V + reads('xs[0]') + loop('swap(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_handed_back': ('func half(w: ViewMut[Int]) -> ViewMut[Int] { return w.slice(0, 2) }\n'
                                  'func put(w: ViewMut[Int], k: Int) { half(w)[0] = k }\n',
                                  V + reads('xs[0]') + loop('put(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_argument_simd': ('', '    var xs: [Int32] = [1, 2, 3, 4]\n    val v = xs.view_mut()\n'
                           '    val w = Simd[Int32, 4].iota()\n' + reads('Int(xs[0])') +
                           loop('(w + Simd[Int32, 4].splat(Int32(k))).store(v, 0)') + WAIT, ['`v`', '`xs`']),
    'view_library': ('import math\n', V + reads('xs[0]') +
                     loop('v[0] = k\n        println("{Math.select_kth(v, 1) >= 0}")') + WAIT, ['`v`', '`xs`']),
    'view_of_field': (PUT, A + '    val v = a.xs.view_mut()\n' + reads('a.xs[0]') + loop('put(v, k)') + WAIT,
                      ['`v`', '`a`']),
    'view_of_row': ('', ROWS + '    val v = rows[0].view_mut()\n' + reads('rows[0][0]') + loop('v.fill(k)') + WAIT,
                    ['`v`', '`rows`']),
    'view_of_array': (PUT, '    var xs: [Int; 4] = [1, 2, 3, 4]\n    val v = xs.view_mut()\n' + reads('xs[0]') +
                      loop('put(v, k)') + WAIT, ['`v`', '`xs`']),
    'view_beside_pointer': (PUT, P + '    val v = a.xs.view_mut()\n' + reads('p.xs[0]') + loop('put(v, k)') + WAIT,
                            ['`v`', '`p`']),
    'view_element_method': ('', '    var bs = [Board(), Board()]\n    var v = bs.view_mut()\n' + reads('bs[0].n') +
                            loop('v[0].bump(k)') + WAIT, ['`v`', '`bs`']),
    'view_element_var_argument': ('func put(var b: Board, k: Int) { b.n = k }\n',
                                  '    var bs = [Board(), Board()]\n    var v = bs.view_mut()\n' +
                                  reads('bs[0].n') + loop('put(v[0], k)') + WAIT, ['`v`', '`bs`']),
    # by how the view is reached
    'view_returned': (HALF, '    var xs = [1, 2, 3]\n    val v = half(xs.view_mut())\n' + reads('xs[0]') +
                      loop('v[0] = k') + WAIT, ['`v`', '`xs`']),
    'view_returned_in_place': (HALF, V + reads('xs[0]') + loop('half(v).fill(k)') + WAIT, ['`v`', '`xs`']),
    'view_returned_method': (CUT, V + '    var c = Cut()\n    val w = c.half(v)\n' + reads('xs[0]') +
                             loop('w[0] = k') + WAIT, ['`w`', '`xs`']),
    'view_returned_value': ('', '    var xs = [1, 2, 3]\n    val f = func(w: ViewMut[Int]) -> ViewMut[Int] '
                            '{ return w.slice(0, 2) }\n    val v = f(xs.view_mut())\n' + reads('xs[0]') +
                            loop('v[0] = k') + WAIT, ['`v`', '`xs`']),
    'view_in_var_argument': ('func aim(var d: ViewMut[Int], s: ViewMut[Int]) { d = s }\n',
                             '    var xs = [1, 2, 3]\n    var o = [4, 5, 6]\n    var v = o.view_mut()\n'
                             '    aim(v, xs.view_mut())\n' + reads('xs[0]') + loop('v[0] = k') + WAIT,
                             ['`v`', '`xs`']),
    'view_assigned': (PUT, '    var xs = [1, 2, 3]\n    var o = [4, 5, 6]\n    var v = o.view_mut()\n'
                      '    if o[0] == 4 { v = xs.view_mut() }\n' + reads('xs[0]') + loop('put(v, k)') + WAIT,
                      ['`v`', '`xs`']),
    'view_matched': (PUT, '    var xs = [1, 2, 3]\n    var o = [4, 5, 6]\n    val v = match o[0] {\n'
                     '        4 -> xs.view_mut()\n        else -> o.view_mut()\n    }\n' + reads('xs[0]') +
                     loop('put(v, k)') + WAIT, ['`v`', '`xs`']),
    # a view parameter beside another name of its list
    'view_parameter': (PUT + fn('work(w: ViewMut[Int], q: [Int])', reads('q[0]') + loop('put(w, k)') + WAIT),
                       A + '    val v = a.xs.view_mut()\n    work(v, a.xs)\n', ['`q`', '`w`', '`work`']),
    'view_parameter_fill': (fn('work(w: ViewMut[Int], q: [Int])', reads('q[0]') + loop('w.fill(k)') + WAIT) +
                            'func mid(w: ViewMut[Int], q: [Int]) { work(w, q) }\n',
                            A + '    val v = a.xs.view_mut()\n    mid(v, a.xs)\n', ['`q`', '`w`', '`work`']),
    'pointer_drop_block': (G + 'nocopy object D {\n    var z: Int\n    init() { self.z = 0 }\n    drop { G.n = 5 }\n'
                           '    readonly func go() { }\n}\n', '    val p: *Board = G\n' + reads('p.n') +
                           loop('val d = D()\n        d.go()') + WAIT, ['`G`', '`p`']),
    # a list, a `var` parameter, the receiver, two names given by one call
    'list_parameter_global': (G + fn('work(q: [Int])', reads('q[0]') + loop('G.xs[0] = k') + WAIT),
                              '    work(G.xs)\n', ['`q`', '`G`', '`work`']),
    'list_parameter_global_callee': (G + 'func put(k: Int) { G.xs[0] = k }\n' +
                                     fn('work(q: [Int])', reads('q[0]') + loop('put(k)') + WAIT),
                                     '    work(G.xs)\n', ['`q`', '`G`']),
    'list_parameter_whole': (fn('work(q: [Int], var b: Board)', reads('q[0]') + loop('b.xs[0] = k') + WAIT),
                             A + '    work(a.xs, a)\n', ['`q`', '`b`', '`a`']),
    'list_parameter_deep': (G + fn('work(q: [Int])', reads('q[0]') + loop('G.xs[0] = k') + WAIT) +
                            'func mid(r: [Int]) { work(r) }\n', '    mid(G.xs)\n', ['`q`', '`G`', '`work`']),
    'list_parameter_recursive': (G + fn('work(q: [Int], d: Int)', '    if d > 0 {\n        work(q, d - 1)\n'
                                        '        return\n    }\n' + reads('q[0]') + loop('G.xs[0] = k') + WAIT),
                                 '    work(G.xs, 3)\n', ['`q`', '`G`']),
    'list_parameter_pair': (fn('work(q: [Int], o: *Board, var b: Board)', reads('q[0]') + loop('b.xs[0] = k') + WAIT),
                            A + '    var c = Board()\n    work(a.xs, c, a)\n', ['`q`', '`b`']),
    'var_parameter_global': (G + fn('work(var b: Board)', reads('b.n') + loop('G.n = k') + WAIT),
                             '    work(G)\n', ['`b`', '`G`']),
    'task_writes_parameter': (G + fn('work(var b: Board)', task('b.n = k') + '    var s = 0\n' + loop('s += G.n') +
                                     '    println("{s >= 0}")\n' + WAIT), '    work(G)\n', ['`b`', '`G`']),
    'loop_over_parameter': ('object Rows {\n    var g: [[Int]]\n    init() { self.g = [[1, 2], [3]] }\n}\n'
                            'var R: Rows = Rows()\n' +
                            fn('work(ps: [[Int]])', '    for row in ps {\n' + reads('row[0]') +
                               loop('R.g[0][0] = k') + WAIT + '    }\n'), '    work(R.g)\n', ['`row`', '`R`']),
    'callback_parameter': (fn('work(q: [Int], f: func() -> Void)', reads('q[0]') + loop('f()') + WAIT),
                           '    var xs = [1, 2]\n    work(xs, func() { xs[0] = 7 })\n', ['`q`', '`f`']),
    # a loop variable
    'loop_variable': ('', ROWS + '    for row in rows {\n' + reads('row[0]') + loop('rows[0][0] = k') + WAIT + '    }\n',
                      ['`rows`', '`row`']),
    # a `shared` object
    'shared_part': ('', SH + reads('p.n') + loop('h.b.n = k') + WAIT, ['`h`', '`p`']),
    'shared_second_handle': ('', SH + '    val h2 = h\n' + reads('p.n') + loop('h2.b.n = k') + WAIT, ['`h2`', '`p`']),
    'shared_callee': ('func put(h: shared Outer, k: Int) { h.b.n = k }\n',
                      SH + reads('p.n') + loop('put(h, k)') + WAIT, ['`h`', '`p`']),
    'shared_held': ('object Hold { val h: shared Outer }\nfunc put(x: Hold, k: Int) { x.h.b.n = k }\n',
                    SH + '    val x = Hold(h)\n' + reads('p.n') + loop('put(x, k)') + WAIT, ['`p`']),
    'shared_global_callee': ('val S = shared Outer()\nfunc put(k: Int) { S.b.n = k }\n',
                             '    val p: *Board = S.b\n' + reads('p.n') + loop('put(k)') + WAIT, ['`S`', '`p`']),
    'shared_part_twice': (fn('work(q: [Int], var b: Board)', reads('q[0]') + loop('b.xs[0] = k') + WAIT),
                          '    val h = shared Outer()\n    work(h.b.xs, h.b)\n', ['`q`', '`b`', '`h`']),
    'shared_list': ('', '    val h = shared [[1, 2], [3]]\n    for row in h {\n' + reads('row[0]') +
                    loop('h[0][0] = k') + WAIT + '    }\n', ['`h`', '`row`']),
    # the handle of a global under a second name, beside a function that names it
    'global_handle': (CELL, '    val h = S\n' + reads('h.v') + loop('put(k)') + WAIT, ['`S`', '`h`']),
    'global_handle_returned': (CELL + 'func give() -> shared Cell { return S }\n',
                               '    val h = give()\n' + reads('h.v') + loop('put(k)') + WAIT, ['`S`', '`h`']),
    'global_handle_in_object': (CELL, '    val x = Keep(S)\n    val h = x.c\n' + reads('h.v') + loop('put(k)') + WAIT,
                                ['`S`', '`h`']),
    'global_handle_in_list': (CELL, '    val l = [S]\n    val h = l[0]\n' + reads('h.v') + loop('put(k)') + WAIT,
                              ['`S`', '`h`']),
    'global_handle_weak': (CELL, '    val w = S.weak()\n    val h = w.shared()\n    if h != null {\n' + reads('h.v') +
                           loop('put(k)') + WAIT + '    }\n', ['`S`', '`h`']),
    'global_handle_destructured': (CELL + 'val (D, N) = (shared Cell(0), 1)\nfunc put_d(k: Int) { D.v = k }\n',
                                   '    val h = D\n' + reads('h.v') + loop('put_d(k)') + WAIT, ['`D`', '`h`']),
    # where the write or the task stands
    'nested_task_reads': ('', P + '    val t = spawn("t") {\n        val u = spawn("u") { println("{p.n >= 0}") }\n'
                          '        await u\n    }\n' + loop('a.n = k') + WAIT, ['`a`', '`p`']),
    'one_path': ('', P + reads('p.n') + '    if a.n == 0 { a.n = 5 }\n' + WAIT, ['`a`', '`p`']),
    'interface_call': (G + 'interface Sink { func put(k: Int) }\nobject W impl Sink { func put(k: Int) { G.n = k } }\n',
                       '    var s: Sink = W()\n    val p: *Board = G\n' + reads('p.n') + loop('s.put(k)') + WAIT,
                       ['`p`']),
    'other_lock': ('', P + '    val m = shared Mutex[Int](0)\n    val m2 = shared Mutex[Int](0)\n' +
                   task('val g = m.lock()\n            acc += p.n + g.get()') +
                   loop('val g = m2.lock()\n        a.n = k + g.get()') + WAIT, ['`a`', '`p`']),
}

NEAR = {
    'after_the_await': ('', P + reads('p.n') + WAIT + loop('a.n = k')),
    'before_the_task': ('', P + loop('a.n = k') + reads('p.n') + WAIT),
    'each_turn_awaits': ('', P + '    for i in range(3) {\n        a.n = i\n' + reads('p.n') + WAIT + '    }\n'),
    'await_gives_the_value': ('', P + '    val t = spawn("t") { return p.n + 1 }\n    a.n = await t\n'),
    'await_on_each_path': ('', P + reads('p.n') + '    if a.xs.len() > 5 {\n        await t\n        a.n = 1\n'
                           '    } else {\n        await t\n    }\n    a.n = 2\n'),
    'deferred_after': ('func work(var a: Board) {\n    val p: *Board = a\n    val t = spawn("t") '
                       '{ println("{p.n >= 0}") }\n    defer { a.n = 2 }\n    await t\n}\n', A + '    work(a)\n'),
    'copy': ('', A + '    val c = a.copy()\n    val p: *Board = c\n' + reads('p.n') + loop('a.n = k') + WAIT),
    'copy_given': (G + fn('work(q: [Int])', reads('q[0]') + loop('G.xs[0] = k') + WAIT), '    work(G.xs.copy())\n'),
    'one_lock': ('', P + '    val m = shared Mutex[Int](0)\n' +
                 task('val g = m.lock()\n            acc += p.n + g.get()') +
                 loop('val g = m.lock()\n        a.n = k + g.get()') + WAIT),
    'both_read': ('func rd(b: *Board) -> Int { return b.n }\n',
                  P + '    var s = 0\n' + reads('p.n') + loop('s += a.n + rd(a)') + WAIT + '    println("{s}")\n'),
    'two_readers': ('', P + reads('p.n') + reads('p.xs[0]', 'u') + WAIT + '    await u\n'),
    'view_after_the_await': (PUT, V + reads('xs[0]') + WAIT + loop('put(v, k)\n        v.fill(k)')),
    'view_before_the_task': (PUT, V + loop('put(v, k)\n        v.fill(k)') + reads('xs[0]') + WAIT),
    'view_read': ('func rd(w: View[Int]) -> Int { return w[0] }\n',
                  V + '    val f = rd\n    var s = 0\n    var o = [4, 5, 6]\n    val ov = o.view_mut()\n' +
                  reads('xs[0]') + loop('s += v[0] + v.len() + rd(v) + f(v) + v.to_list()[0]\n'
                                        '        ov.copy_from(v)') + WAIT + '    println("{s}")\n'),
    'view_argument_only_read': (HALF + 'func tell(w: ViewMut[Int]) -> Int {\n    var s = w.len()\n'
                                '    for x in w { s += x }\n    return s + half(w)[0] + w.slice(0, 1).to_list()[0]\n}\n',
                                V + '    var s = 0\n    val u = half(v)\n' + reads('xs[0]') +
                                loop('s += tell(v) + u[0]') + WAIT + '    println("{s}")\n'),
    'view_of_other': (PUT + HALF, '    var xs = [1, 2, 3]\n    var o = [4, 5, 6]\n    val v = o.view_mut()\n'
                      '    val w = half(v)\n' + reads('xs[0]') +
                      loop('put(v, k)\n        v.fill(k)\n        w[0] = k\n        v.copy_from(xs.view())') + WAIT),
    'view_of_other_field': (PUT, '    var o = Outer()\n    val v = o.b.xs.view_mut()\n' + reads('o.c.xs[0]') +
                            loop('put(v, k)') + WAIT),
    'view_of_other_row': (PUT, ROWS + '    val v = rows[1].view_mut()\n' + reads('rows[0][0]') +
                          loop('put(v, k)') + WAIT),
    'view_method_of_other': (CUT, '    var xs = [1, 2, 3]\n    var c = Cut()\n    val w = c.half(xs.view_mut())\n' +
                             reads('c.n') + loop('w[0] = k') + WAIT),
    'view_parameter_of_other': (PUT + fn('work(w: ViewMut[Int], q: [Int])', reads('q[0]') + loop('put(w, k)') + WAIT),
                                A + '    var o = [4, 5, 6]\n    val v = o.view_mut()\n    work(v, a.xs)\n'),
    'view_one_lock': (PUT, V + '    val m = shared Mutex[Int](0)\n' +
                      task('val g = m.lock()\n            acc += xs[0] + g.get()') +
                      loop('val g = m.lock()\n        put(v, k + g.get())') + WAIT),
    'other_field': ('', P + reads('p.n') + loop('a.xs[0] = k') + WAIT),
    'other_element': ('', P + reads('p.xs[1]') + loop('a.xs[0] = k') + WAIT),
    'length_and_element': ('', P + reads('p.xs.len()') + loop('a.xs[0] = k') + WAIT),
    'other_part': ('', '    var o = Outer()\n    val p: *Board = o.b\n' + reads('p.n') + loop('o.c.bump(k)') + WAIT),
    'other_object': ('', P + '    var b = Board()\n' + reads('p.n') + loop('b.n = k') + WAIT),
    'pointer_moved_on': ('', A + '    var b = Board()\n    var p: *Board = a\n    println("{p.n}")\n    p = b\n' +
                         reads('p.n') + loop('a.n = k') + WAIT),
    'other_arguments': (fn('work(q: [Int], var b: Board)', reads('q[0]') + loop('b.xs[0] = k') + WAIT),
                        A + '    var c = Board()\n    work(a.xs, c)\n    work(c.xs, a)\n'),
    'other_list_of_the_object': ('object Two {\n    var xs: [Int]\n    var ys: [Int]\n    init() {\n'
                                 '        self.xs = [1]\n        self.ys = [2]\n    }\n}\nvar T: Two = Two()\n' +
                                 fn('work(q: [Int])', reads('q[0]') + loop('T.ys[0] = k') + WAIT), '    work(T.xs)\n'),
    'callback_of_other': (fn('work(q: [Int], f: func() -> Void)', reads('q[0]') + loop('f()') + WAIT),
                          '    var xs = [1, 2]\n    var ys = [1, 2]\n    work(xs, func() { ys[0] = 7 })\n'),
    'other_shared_object': ('', SH + '    val h2 = shared Outer()\n' + reads('p.n') + loop('h2.b.n = k') + WAIT),
    'other_shared_part': ('', SH + reads('p.n') + loop('h.c.n = k') + WAIT),
    # nothing gives the handle of the global another name
    'global_other_handle': (CELL, '    val h = shared Cell(1)\n' + reads('h.v') + loop('put(k)') + WAIT +
                            '    S.bump()\n    println("{S.v}")\n'),
    'global_other_in_object': (CELL, '    val x = shared Keep(shared Cell(1))\n' + task('x.c.v = k') + loop('put(k)') +
                               WAIT),
    'global_other_weak': (CELL, '    val c = shared Cell(1)\n    val w = c.weak()\n    val h = w.shared()\n'
                          '    if h != null {\n' + reads('h.v') + loop('put(k)') + WAIT + '    }\n'),
    'global_other_destructured': (CELL + 'val (D, E) = (shared Cell(0), shared Cell(0))\n'
                                  'func put_d(k: Int) { D.v = k }\n',
                                  '    val h = E\n    val x = shared Cell(1)\n' +
                                  task('acc += h.v + x.v') + loop('put_d(k)') + WAIT),
    'loop_over_handles': ('', '    val h = shared Outer()\n    val hs = [h, h]\n    for x in hs {\n' +
                          task('x.b.n = k') + WAIT + '    }\n    println("{h.b.n}")\n'),
    'tasks_kept': ('object Cell {\n    var v: Int\n    init(v: Int) { self.v = v }\n}\n', '    var ts: [Task[Int]] = []\n    for i in range(3) {\n'
                   '        val c = shared Cell(i)\n        val t = spawn("t") {\n            c.v = c.v + 1\n'
                   '            return c.v\n        }\n        ts.push(t.take())\n    }\n    var s = 0\n'
                   '    for i in range(3) { s += await ts[i] }\n    val d = shared Cell(0)\n    for x in [d, d] {\n'
                   '        x.v = x.v + 1\n    }\n    println("{s}")\n'),
    'task_object': ('', P + task('var q = Board()\n            q.n = k\n            acc += q.n + p.n') + WAIT),
    'scalar_loop_variable': ('', '    var xs = [1, 2]\n    for x in xs {\n' + reads('x') + loop('xs[0] = k') + WAIT +
                             '    }\n'),
    'channel': ('', P + '    val c = Channel[Int](1000)\n' + task('c.send(p.n)') + loop('println("{c.recv()}")') + WAIT),
}

# What a function writes of the object of the global `S` without naming `S`
# in the place it writes (#3664): the function's summary names `S` as it
# does for `S.v = k`. The task reads `S.v`, the function runs beside it.
NODE = '''object Node {
    var v: Int
    var next: shared Node?
    init(v: Int) {
        self.v = v
        self.next = null
    }
    func bump() { self.v += 1 }
    func tail() -> shared Node? { return self.next }
}
object Keep {
    var c: shared Node
    var d: shared Node
    init(c: shared Node, d: shared Node) {
        self.c = c
        self.d = d
    }
    func set_d(x: shared Node) { self.d = x }
    readonly func get() -> shared Node { return self.c }
}
object Crate[T] {
    var x: T
    init(x: T) { self.x = x }
    readonly func get() -> T { return self.x }
}
object Weak {
    var w: weak Node
    init(c: shared Node) { self.w = c.weak() }
}
interface Sink { func put(c: shared Node, k: Int) }
object W impl Sink { func put(c: shared Node, k: Int) { c.v = k } }
enum Slot { Has(shared Node), Empty }
val S = shared Node(0)
val KEEP = Keep(S, S)
var LIST: [shared Node] = [S]
func new() -> shared Node { return shared Node(5) }
func get() -> shared Node { return S }
func maybe(k: Int) -> shared Node? {
    if k >= 0 { return S }
    return null
}
func slot() -> Slot { return Slot.Has(S) }
func same(c: shared Node) -> shared Node { return c }
func id[T](x: T) -> T { return x }
func poke(c: shared Node, k: Int) { c.v = k }
func poke_deep(c: shared Node, k: Int, n: Int) {
    if n == 0 { poke(c, k) } else { poke_deep(c, k, n - 1) }
}
func poke_weak(w: weak Node, k: Int) {
    val c = w.shared()
    if c != null { c.v = k }
}
func poke_all(cs: [shared Node], k: Int) { for c in cs { c.v = k } }
func run(f: func(shared Node, Int) -> Void, c: shared Node, k: Int) { f(c, k) }
func give(var c: shared Node) { c = S }
func link(c: shared Node) {
    val d = c
    d.next = S
}
'''
RENAMED = {
    'local': 'val n = S\n n.v = k',
    'local_method': 'val n = S\n n.bump()',
    'local_assigned': 'var n = new()\n n = S\n n.v = k',
    'local_on_one_path': 'var n = new()\n if k > 3 { n = S }\n n.v = k',
    'local_next_turn': 'var n = new()\n for i in range(2) {\n n.v = k\n n = S\n }',
    'local_kept_before': 'var n = S\n val m = n\n n = new()\n m.v = k',
    'local_deferred': 'var n = new()\n defer { n.v = k }\n n = S',
    'local_destructured': 'val (n, m) = (S, 1)\n n.v = k + m',
    'field_of_global': 'val n = KEEP.c\n n.v = k',
    'field_of_local': 'var q = Keep(S, new())\n q.c.v = k',
    'field_assigned': 'var q = Keep(new(), new())\n q.d = S\n q.d.v = k',
    'field_by_method': 'var q = Keep(new(), new())\n q.set_d(S)\n q.d.v = k',
    'field_got': 'val q = Keep(S, new())\n val n = q.get()\n n.v = k',
    'next_of_new': 'val n = new()\n n.next = S\n val m = n.next\n if m != null { m.v = k }',
    'next_under_other_name': 'val n = new()\n val o = n\n o.next = S\n val m = n.next\n if m != null { m.v = k }',
    'next_by_callee': 'val n = new()\n link(n)\n val m = n.tail()\n if m != null { m.v = k }',
    'element': 'val ns: [shared Node] = [S]\n val n = ns[0]\n n.v = k',
    'element_pushed': 'var ns: [shared Node] = []\n ns.push(S)\n val n = ns[0]\n n.v = k',
    'element_of_global': 'val n = LIST[0]\n n.v = k',
    'loop_variable': 'for n in LIST { n.v = k }',
    'result': 'get().v = k',
    'result_kept': 'val n = get()\n n.v = k',
    'result_optional': 'val n = maybe(k)\n if n != null { n.v = k }',
    'result_of_argument': 'val n = same(S)\n n.v = k',
    'result_generic': 'val n = id(S)\n n.v = k',
    'result_generic_method': 'val q = Crate(S)\n val n = q.get()\n n.v = k',
    'payload': 'match slot() {\n Slot.Has(n) -> { n.v = k }\n Slot.Empty -> { }\n }',
    'helper': 'poke(S, k)',
    'helper_deep': 'poke_deep(S, k, 3)',
    'helper_of_local': 'val n = S\n poke(n, k)',
    'helper_of_list': 'poke_all([S], k)',
    'helper_gives': 'var n = new()\n give(n)\n n.v = k',
    'weak_local': 'val w = S.weak()\n val n = w.shared()\n if n != null { n.v = k }',
    'weak_argument': 'poke_weak(S.weak(), k)',
    'weak_field': 'val q = Weak(S)\n val n = q.w.shared()\n if n != null { n.v = k }',
    'interface': 'var s: Sink = W()\n s.put(S, k)',
    'callback': 'run(poke, S, k)',
    'callback_lambda': 'run(func(c: shared Node, j: Int) { c.v = j }, S, k)',
    'closure': 'val n = S\n val f = func() { n.v = k }\n f()',
    'task_result': 'val u = spawn("u") { return S }\n val n = await u\n n.v = k',
}
# Correct neighbours: `S` is near, and what is written is not its object.
OTHER = {
    'new': 'val n = new()\n n.v = S.v',
    'given_after': 'var n = new()\n n.v = k\n n = S\n println("{n.v >= 0}")',
    'replaced': 'var n = S\n n = new()\n n.v = k',
    'replaced_each_turn': 'var n = S\n for i in range(2) {\n n = new()\n n.v = k\n }',
    'other_field': 'var q = Keep(S, new())\n q.d.v = k',
    'other_field_assigned': 'var q = Keep(new(), new())\n q.c = S\n q.d.v = k',
    'other_field_by_method': 'var q = Keep(new(), new())\n q.set_d(S)\n q.c.v = k',
    'holder': 'val n = new()\n n.next = S\n n.v = k',
    'linked_after': 'val n = new()\n val m = n.next\n if m != null { m.v = k }\n n.next = S',
    'helper': 'poke_deep(new(), k, 3)\n poke_all([new()], k)',
    'generic': 'val n = id(new())\n n.v = k',
    'callback': 'run(poke, new(), k)',
    'weak': 'val n = new()\n poke_weak(n.weak(), k)',
    'reads': 'val n = same(S)\n println("{n.v >= 0}")',
}


def renamed(stmts):
    lines = ''.join('    ' + x.strip() + '\n' for x in stmts.split('\n'))
    return NODE + fn('work(k: Int)', lines), reads('S.v') + loop('work(k)') + WAIT


for _name, _stmts in RENAMED.items():
    RACES['renamed_' + _name] = renamed(_stmts) + (['`S`'],)
for _name, _stmts in OTHER.items():
    NEAR['renamed_' + _name] = renamed(_stmts)
RACES['renamed_beside'] = (NODE, '    val n = S\n' + reads('S.v') + loop('n.v = k') + WAIT, ['`S`'])
RACES['renamed_beside_helper'] = (NODE, reads('S.v') + loop('poke(S, k)') + WAIT, ['`S`'])
RACES['renamed_captured'] = (NODE + fn('work(k: Int)', '    poke(S, k)\n'),
                             '    val h = S\n' + reads('h.v') + loop('work(k)') + WAIT, ['`S`', '`h`'])
RACES['renamed_captured_weak'] = (NODE + fn('work(k: Int)', '    poke(S, k)\n'),
                                  '    val h = S.weak()\n    val c = h.shared()\n    if c != null {\n' +
                                  reads('c.v') + loop('work(k)') + WAIT + '    }\n', ['`S`'])
NEAR['renamed_after_the_await'] = (NODE + fn('work(k: Int)', '    poke(S, k)\n'),
                                   reads('S.v') + WAIT + loop('work(k)'))
NEAR['renamed_before_the_task'] = (NODE + fn('work(k: Int)', '    poke(S, k)\n'),
                                   loop('work(k)') + reads('S.v') + WAIT)


# The sanitizer does not see these in three runs: the write is one, or a
# lock of its own orders the two threads most of the time.
QUIET = {'one_path', 'nested_task_reads', 'other_lock', 'pointer_whole', 'renamed_task_result'}


def program(decls, body, marked):
    text = HEAD + decls + 'func main() {\n' + body + '}\n'
    if marked:
        text = re.sub(r'^func ', '//iron:borrow\nfunc ', text, flags=re.M)
    return text


# The C of these does not compile yet, for a cause of its own: an element of
# a captured array of fixed size (#1768).
UNBUILT = {'view_of_array'}


def ironc(args, cwd, env=None):
    p = subprocess.run(args, cwd=cwd, capture_output=True, text=True, errors='replace', timeout=600,
                       env=dict(os.environ, **(env or {})))
    return p.returncode, p.stdout + p.stderr


def one(tool, work, name, entry, sanitize):
    racy = len(entry) == 3
    bad = []
    d = os.path.join(work, ('race_' if racy else 'near_') + name)
    os.makedirs(d)
    for mode, marked in (('on', False), ('strict', False), ('off', True)):
        path = os.path.join(d, f'{mode}.iron')
        with open(path, 'w', encoding='utf-8') as f:
            f.write(program(entry[0], entry[1], marked))
        code, out = ironc([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, path], d)
        errors = [x for x in out.split('\n') if x.startswith('error')]
        if racy:
            hit = [e for e in errors if e.startswith('error[E0379]')]
            if code == 0 or not hit or len(hit) != len(errors):
                bad.append(f'{name} ({mode}): not refused with E0379 alone: {errors}')
            elif not any(all(w in e for w in entry[2]) for e in hit):
                bad.append(f'{name} ({mode}): the message names not all of {entry[2]}: {hit}')
        elif code or errors:
            bad.append(f'{name} ({mode}): refused: {errors or out[-300:]}')
    if sanitize and name not in UNBUILT:
        path = os.path.join(d, 'run.iron')
        with open(path, 'w', encoding='utf-8') as f:
            text = program(entry[0], entry[1], False)
            # A view is pinned under a lock of the runtime, which orders a task
            # that starts when the loop beside it is over: that loop has to
            # last longer than a thread takes to start on a busy machine.
            if name.startswith('view_') and name != 'view_library':
                text = text.replace('range(1000)', 'range(400000)')
            f.write(text)
        exe = os.path.join(d, 'run')
        code, out = ironc([tool, 'build', '--borrow-check=off', path, '-o', exe], d,
                          {'IRON_CFLAGS': '-fsanitize=thread -g -O1'})
        if code:
            return bad + [f'{name}: sanitized build failed: {out[-400:]}']
        seen = 0
        runs = 0
        while runs < 3 or (racy and not seen and runs < 12 and name not in QUIET):
            _, out = ironc([exe], d, {'TSAN_OPTIONS': 'exitcode=0'})
            seen += 'ThreadSanitizer: data race' in out
            runs += 1
        print(f'  {"race" if racy else "near"} {name}: reported in {seen} of {runs} runs', flush=True)
        if bool(seen) != racy and name not in QUIET:
            bad.append(f'{name}: the sanitizer reports a race in {seen} of {runs} runs')
    return bad


# A library is known by its stub, which says what a function gives to a task
# and what it writes.
STUB = '''-- iron-stub: auto-generated from src/lib.iron of gen v0.1.0. Do not edit.
-- iron-stub-borrow: 13
-- iron-stub-abi: 1
pub object Board {
    pub var xs: [Int]
    //iron:caps none
    //iron:stamp verified full
    //iron:clashes does self.xs:ro; exact;
    //iron:changes self{Board}.xs
    pub init() {
    }
}

//iron:caps io spawn
//iron:stamp verified full
//iron:summary task(q), writes(b)
//iron:clashes exact;
//iron:changes blocks
pub func work(q: [Int], var b: Board) {
}
'''


# What a library's functions do with handles crosses in their stubs (#3664).
HANDLES = '''-- iron-stub: auto-generated from src/lib.iron of gen v0.1.0. Do not edit.
-- iron-stub-borrow: 13
-- iron-stub-abi: 1
pub object Cell {
    pub var v: Int
    //iron:caps none
    //iron:stamp verified full
    //iron:changes self{Cell}.v
    pub init(v: Int) {
    }
}

//iron:caps none
//iron:stamp verified full
//iron:summary writes-shared(c)
//iron:changes none
pub func poke(c: shared Cell) {
}

//iron:caps none
//iron:stamp verified full
//iron:summary none
//iron:changes none
pub func peek(c: shared Cell) -> Int {
}

//iron:caps none
//iron:stamp verified full
//iron:summary hands(c>result)
//iron:changes none
pub func same(c: shared Cell) -> shared Cell {
}
'''


def handles_library(tool, work):
    bad = []
    for name, code, racy in (('stub_poke', 'poke(S)', True), ('stub_same', 'val n = same(S)\n    n.v = 1', True),
                             ('stub_peek', 'println("{peek(S)}")', False), ('stub_new', 'poke(same(Cell_new()))', False)):
        path = os.path.join(work, name + '.iron')
        app = ('val S = shared Cell(0)\nfunc Cell_new() -> shared Cell { return shared Cell(1) }\n' +
               fn('work(k: Int)', '    ' + code + '\n') + 'func main() {\n' + reads('S.v') + loop('work(k)') + WAIT + '}\n')
        with open(path, 'w', encoding='utf-8') as f:
            f.write(f'-- @file: "gen.iron-stub" @line: 1 @lines: {HANDLES.count(chr(10))}\n{HANDLES}'
                    f'-- @file: "app.iron" @line: 1\n{app}')
        for mode in ('on', 'strict'):
            _, out = ironc([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, '--packed-source', path], work)
            errors = [x for x in out.split('\n') if x.startswith('error')]
            if racy != bool(errors) or any('E0379' not in e or '`S`' not in e for e in errors):
                bad.append(f'{name} ({mode}): {errors or out[-300:]}')
    return bad


def library(tool, work):
    bad = handles_library(tool, work)
    for name, call, racy in (('stub_one_value', 'work(a.xs, a)', True), ('stub_two_values', 'work(a.xs, b)', False)):
        path = os.path.join(work, name + '.iron')
        with open(path, 'w', encoding='utf-8') as f:
            f.write(f'-- @file: "gen.iron-stub" @line: 1 @lines: {STUB.count(chr(10))}\n{STUB}'
                    f'-- @file: "app.iron" @line: 1\nfunc main() {{\n    var a = Board()\n    var b = Board()\n'
                    f'    {call}\n    println("{{a.xs.len() + b.xs.len()}}")\n}}\n')
        for mode in ('on', 'strict'):
            code, out = ironc([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, '--packed-source', path],
                              work)
            errors = [x for x in out.split('\n') if x.startswith('error')]
            if racy != bool(errors) or any('E0379' not in e or 'one value' not in e for e in errors):
                bad.append(f'{name} ({mode}): {errors or out[-300:]}')
    return bad


# What a function of a library does with a view it may write through is not
# shown: its body is not there (#2440).
VIEW_STUB = STUB[:STUB.index('//iron:caps io spawn')] + '''//iron:caps io spawn
//iron:stamp verified full
//iron:summary task(q)
//iron:clashes exact;
//iron:changes blocks
pub func beside(q: [Int], w: ViewMut[Int]) {
}

//iron:caps none
//iron:stamp verified full
//iron:clashes exact;
//iron:changes none
pub func through(w: ViewMut[Int]) {
}
'''


def library_views(tool, work):
    bad = []
    there = ('    val v = a.xs.view_mut()\n    val t = spawn("t") {{ println("{{{}.xs[0]}}") }}\n    through(v)\n'
             '    await t\n')
    for name, code, words in (('view_one_value', '    beside(a.xs, a.xs.view_mut())\n', 'one value'),
                              ('view_two_values', '    beside(a.xs, b.xs.view_mut())\n', None),
                              ('view_given', there.format('a'), '`v` is written'),
                              ('view_given_other', there.format('b'), None)):
        path = os.path.join(work, 'stub_' + name + '.iron')
        with open(path, 'w', encoding='utf-8') as f:
            f.write(f'-- @file: "gen.iron-stub" @line: 1 @lines: {VIEW_STUB.count(chr(10))}\n{VIEW_STUB}'
                    f'-- @file: "app.iron" @line: 1\nfunc main() {{\n    var a = Board()\n    var b = Board()\n'
                    f'{code}    println("{{a.xs.len() + b.xs.len()}}")\n}}\n')
        for mode in ('on', 'strict'):
            _, out = ironc([tool, 'check', '--no-borrow-cache', '--borrow-check=' + mode, '--packed-source', path], work)
            errors = [x for x in out.split('\n') if x.startswith('error')]
            if bool(words) != bool(errors) or any('E0379' not in e or words not in e for e in errors):
                bad.append(f'stub_{name} ({mode}): {errors or out[-300:]}')
    return bad


def main(argv):
    tool = os.path.abspath(argv[1])
    jobs = int(argv[argv.index('--jobs') + 1]) if '--jobs' in argv else 2
    cases = list(RACES.items()) + list(NEAR.items())
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(jobs) as pool:
        found = list(pool.map(lambda c: one(tool, work, c[0], c[1], '--tsan' in argv), cases))
        found.append(library(tool, work))
        found.append(library_views(tool, work))
    bad = [b for r in found for b in r]
    print('\n'.join(bad))
    if bad:
        print(f'lent_names_matrix FAILED: {len(bad)}')
        return 1
    print(f'lent_names_matrix OK ({len(RACES)} races refused, {len(NEAR)} neighbours accepted, three modes)')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
