#!/usr/bin/env python3
"""What ends without an expression of its own runs its `drop` block, and the
block may change the list a view is of (#3130).

The flow of the views had an event for every expression and assignment, and
none for the end of a block, a match arm or a round, nor for the end of a
temporary. A view taken after such a value was made, and kept in a variable
that outlives it, read freed memory on every build.

  LOCALS   one local for every kind of value that runs the block
  LEAVES   one way to leave its block for every kind (fall, break, continue)
  OTHERS   bindings of arms and rounds, temporaries, loops and matches over
           a temporary, what a call or a loop keeps, `copy` blocks, lambdas
  VIEWS    what the view is of and how the block changes it
  CALLERS  the view is one of a parameter: the caller that gives the list is
           told where the checker is on, and an unchecked build stops
  CLEAN    near misses: accepted in the three modes, clean under valgrind

Every program of the first four is E0377 in the unchecked mode and with
--borrow-check=on and strict, and when it is built with --no-borrow-check it
reads freed memory (valgrind), or stops where the generated code pins the
view (one held across a function value, #2963): no rejection is of a program
that would have run clean.

Usage: scope_end_drop_view_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
"""

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PROGRAM = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var xs: [String] = [name(1), name(2)]
var other: [String] = [name(3)]
var text: String = name(7)
var plain: String = name(6)
object Shelf {
    var items: [String]
    init() { self.items = [name(1), name(2)] }
}
var shelves: [Shelf] = [Shelf()]
func grow() { for i in range(100) { xs.push(name(i)) } }
val stored: func() -> Void = grow
interface Act { func act() }
object Grower impl Act {
    val k: Int
    init() { self.k = 0 }
    func act() { grow() }
}
interface Step { func run() }
object D impl Step {
    var n: Int
    init() { self.n = 0 }
    func run() { self.n += 1 }
    func ok() -> Bool { return self.n == 0 }
    drop { @CHANGE }
}
nocopy object N {
    var n: Int
    init() { self.n = 0 }
    drop { grow() }
}
object Pair {
    var h: shared D
    init() { self.h = shared D() }
}
var held: shared D = shared D()
func let_go() { held = shared D() }
func refill(var l: [D], old: [D]) { l.push(D()) }
func renew() -> Int {
    held = shared D()
    return 1
}
func pick_late(d: shared D, n: Int, v: View[String]) -> View[String] { return v }
var row: [shared D; 1] = [shared D()]
func renew_row() { row[0] = shared D() }
var cells: [E; <= 2] = [E.Has(D())]
func clear_cells() { cells.clear() }
object Desk {
    var row: [shared D; 1]
    init() { self.row = [shared D()] }
    func see(n: Int, v: View[String]) -> View[String] { return v }
}
var desk: shared Desk = shared Desk()
func new_desk() -> Int {
    desk = shared Desk()
    return 1
}
object Holder {
    var d: D
    init() { self.d = D() }
}
object Quiet impl Step {
    var n: Int
    init() { self.n = 0 }
    func run() { self.n += 1 }
}
enum E { Has(D), None }
enum G[T] { Some(T), Nothing }
enum Kept { One(N), Two(Step), Three([D]), Four }
func make() -> D { return D() }
func several() -> [D] { return [D(), D()] }
func pick(d: D, v: View[String]) -> View[String] { return v }
func pick_kept(d: N, v: View[String]) -> View[String] { return v }
func pick_enum(d: E, v: View[String]) -> View[String] { return v }
func pick_handle(d: shared D, v: View[String]) -> View[String] { return v }
func pick_call(f: func() -> Bool, v: View[String]) -> View[String] { return v }
func put(var o: View[String], d: D, l: View[String]) -> Bool {
    o = l
    return true
}
func sink(d: Step) { }
func closure() -> func() -> Bool {
    val d = D()
    return func() -> Bool { return d.n == 0 }
}
func attempt() -> Result[D, String] { return Result.Ok(D()) }
func fails() -> Result[Int, String] { return Result.Err("no") }
func note(var o: View[String], l: View[String]) -> Bool {
    o = l
    return true
}
func count_of(d: D) -> Int { return d.n }
func first_of(l: [D]) -> D { return l[0] }
func locked() -> shared Mutex[D] { return shared Mutex(D()) }
object Key impl Hashable {
    val l: [D]
    init() { self.l = [D()] }
    pure func hash() -> Int { return 1 }
    pure func equals(o: Hashable) -> Bool { return true }
}
@TOP
func main() {
var v = other.view()
@BODY
println(v[0].upper())
}
'''

TAKE = 'v = xs.view()'


def block(local):
    return f'if true {{\n{local}\n{TAKE}\n}}'


# a copy of one ends what `held` refers to, unless another handle does too
RENEWS = 'object Renews {\nval n: Int\ncopy { held = shared D() }\n}'

LOCALS = {
    'object': 'val d = D()',
    'nocopy': 'val d = N()',
    'part': 'val d = Holder()',
    'iface': 'val d: Step = D()',
    'iface_var': 'var d: Step = D()',
    'enum': 'val d = E.Has(D())',
    'generic_enum': 'val d = G.Some(D())',
    'optional': 'val d: D? = D()',
    'optional_set': 'var d: D? = null\nif xs.len() > 1 { d = D() }',
    'shared': 'val d = shared D()',
    'list': 'val d = [D()]',
    'list_filled': 'var d: [D] = []\nd.push(D())',
    'map': 'var d: Map[Int, D] = Map()\nd.put(1, D())',
    'tuple': 'val d = (D(), 1)',
    'names_of_tuple': 'val (d, n) = (D(), 1)',
    'array': 'val d: [D; 2] = [D(), D()]',
    'box': 'val d = Box(D())',
    'result': 'val d = attempt()',
    'closure': 'val d = closure()',
    'capture': 'val q = D()\nval d = func() -> Bool { return q.n == 0 }',
    'copy_of_element': 'val d = several()[0]',
    'taken_on_a_path': 'val d: Step = D()\nif xs.len() > 90 { sink(d.take()) }',
    'set_again': 'var d: Step = D()\nsink(d.take())\nd = D()',
    'second_name': 'var h = shared D()\nval d = h\nh = shared D()',
    'second_name_by_call': 'val d = held\nlet_go()',
    'handle_in_heap_value': 'val o = heap Pair()\nval d = o.h\nfree o',
    'unnamed_in_tuple': 'val (_, n) = (D(), 1)\nprintln("{n}")',
    'enum_of_name': 'val q = D()\nval d = E.Has(q)',
    'filled_from_itself': 'var d = [D()]\nd.push(first_of(d.take()))',
    'filled_by_call': 'var d = [D()]\nrefill(d, d.take())',
    'guard_of_temporary': 'val d = locked().lock()',
    'guard_of_replaced': 'var m = shared Mutex(D())\nval d = m.lock()\nm = shared Mutex(D())',
}

LEAVES = {
    'break': f'while true {{\nval d = D()\n{TAKE}\nbreak\n}}',
    'break_of_inner_block': f'while true {{\nval d = D()\nif true {{\n{TAKE}\nbreak\n}}\n}}',
    'end_of_round': f'for i in range(2) {{\nval d = D()\n{TAKE}\n}}',
    'read_in_next_round': f'for i in range(2) {{\nprintln(v[0].upper())\nval d = D()\n{TAKE}\n}}',
    'continue': f'for i in range(2) {{\nval d = D()\n{TAKE}\nif i > 0 {{ continue }}\n'
                'println("{i}")\n}',
    'else': f'if xs.len() > 5 {{ println("no") }} else {{\nval d = D()\n{TAKE}\n}}',
    'deferred': f'if true {{\ndefer println("bye")\nval d = D()\n{TAKE}\n}}',
    'arena': f'var a = Arena(4096)\nin a {{\nval d = D()\n{TAKE}\n}}',
    'value_match': f'val k = match xs.len() {{\n2 -> {{\nval d = D()\n{TAKE}\n3\n}}\nelse -> 4\n}}\n'
                   'println("{k}")',
}

# A `match` keeps what a view or a pointer in its subject is of (#3142).
STAND = """interface Tag { readonly func num() -> Int }
object Plain impl Tag {
val k: Int
readonly func num() -> Int { return self.k }
}
object Slot {
var tag: Tag
init() { self.tag = Plain(1) }
}
object Stand {
var es: [E2]
var slots: [Slot]
var d: D
init() {
self.es = [E2.Has(1)]
self.slots = [Slot()]
self.d = D()
}
}
nocopy object Case {
var e: E2
var d: D
init() {
self.e = E2.Has(1)
self.d = D()
}
}
enum E2 { Has(Int), Not }
var stand: shared Stand = shared Stand()
func stands() -> Stand { return Stand() }
func now() -> shared Stand { return stand }
func same(v: View[E2]) -> View[E2] { return v }
func from(v: View[E2], n: Int) -> View[E2] { return v.slice(n, 1) }
//iron:noborrow
func inside(b: Box[Case]) -> *unchecked Case { return b.unwrap() }
"""


def matched(subject, first='', arm='Has(_)'):
    return f'match {subject} {{\n{arm} -> {{\n{first}{TAKE}\n}}\nelse -> {{ }}\n}}'


# declarations, the statements of main
OTHERS = {
    'match_through_view': (STAND, matched('stands().es.view()[0]')),
    'match_through_view_type': (STAND, matched('stands().slots.view()[0].tag', arm='Plain(p)')),
    'match_through_slice': (STAND, matched('stands().es.view().slice(0, 1)[0]')),
    'match_through_view_given': (STAND, matched('same(stands().es.view())[0]')),
    'match_through_view_of_handle': (STAND, matched('now().es.view()[0]', 'stand = shared Stand()\n')),
    'match_through_pointer': (STAND, matched('Box(Case()).unwrap().e')),
    'match_through_pointer_given': (STAND, matched('inside(Box(Case())).e')),
    'arm_copy': ('', f'val e = E.Has(D())\nmatch e {{\nHas(d) -> {{ {TAKE} }}\nNone -> {{ }}\n}}'),
    'round_of_map': ('', f'var m: Map[Int, D] = Map()\nm.put(1, D())\nfor (k, d) in m {{ {TAKE} }}'),
    'match_on_temporary': ('', f'match E.Has(D()) {{\nHas(_) -> {{ {TAKE} }}\nNone -> {{ }}\n}}'),
    'match_left_by_break': ('', f'for i in range(1) {{\nmatch attempt() {{\nOk(d) -> {{\n{TAKE}\n'
                                'break\n}\nErr(e) -> { }\n}\n}'),
    'loop_over_temporary': ('', f'for d in several() {{ {TAKE} }}'),
    'loop_left_by_break': ('', f'for d in several() {{\n{TAKE}\nbreak\n}}'),
    'argument': ('', 'v = pick(D(), xs.view())'),
    'argument_nocopy': ('', 'v = pick_kept(N(), xs.view())'),
    'argument_enum': ('', 'v = pick_enum(E.Has(D()), xs.view())'),
    'argument_handle': ('', 'v = pick_handle(shared D(), xs.view())'),
    'argument_closure': ('', 'val d = D()\nv = pick_call(func() -> Bool { return d.n == 0 }, xs.view())'),
    'argument_from_map': ('', 'var m: Map[Int, D] = Map()\nm.put(1, D())\nv = pick(m.get(1), xs.view())'),
    'initializer': ('', 'val w = pick(D(), xs.view())\nv = w'),
    'left_in_variable': ('', 'val k = put(v, D(), xs.view())'),
    'condition': ('', 'if put(v, D(), xs.view()) { println("yes") }'),
    'method': ('object H {\nvar k: Int\ninit() { self.k = 0 }\nfunc go() {\nvar v = other.view()\n'
               + block('val d = D()') + '\nprintln(v[0].upper())\n}\n}', 'var h = H()\nh.go()'),
    'given_lambda': ('func run(f: func() -> Void) { f() }',
                     'run(func() {\nvar v = xs.view()\n' + block('val d = D()')
                     + '\nprintln(v[0].upper())\n})'),
    'generic': ('func use[T](x: T) {\nvar v = other.view()\n' + block('val d: [T] = [x]')
                + '\nprintln(v[0].upper())\n}', 'use(D())'),
    'round_of_map_of_lists': ('', f'var m: Map[Int, [D]] = Map()\nm.put(1, [D()])\nfor (k, d) in m {{ {TAKE} }}'),
    'round_of_set': ('', f'var m: Set[Key] = Set()\nm.add(Key())\nfor k in m {{ {TAKE} }}'),
    'round_of_map_replaced': ('var m: Map[Int, shared D] = Map()\nfunc change() { m.put(1, shared D()) }',
                              f'm.put(1, shared D())\nfor (k, d) in m {{\nchange()\n{TAKE}\n}}'),
    'list_from_map': ('func use(var o: View[String], d: [D], l: View[String]) { o = l }',
                      'var m: Map[Int, [D]] = Map()\nm.put(1, [D()])\nuse(v, m.get(1), xs.view())'),
    'argument_ends_with_call': ('', 'println(pick(D(), xs.view())[0])'),
    'argument_ends_before_loop': ('', 'for s in pick(D(), xs.view()) { println(s) }'),
    'argument_nocopy_ends_before_loop': ('', 'for s in pick_kept(N(), xs.view()) { println(s) }'),
    'argument_ends_in_text': ('', 'println("{put(v, D(), xs.view())} {v[0]}")'),
    'argument_enum_of_name': ('', 'val d = D()\nv = pick_enum(E.Has(d), xs.view())'),
    'match_on_enum_of_name': ('', f'val d = D()\nmatch E.Has(d) {{\nHas(_) -> {{ {TAKE} }}\n'
                              'None -> { }\n}'),
    'operand_kept_for_call': ('', 'v = pick_late(held, renew(), xs.view())'),
    'operand_kept_from_list': ('var several_held: [shared D] = [shared D()]\nfunc change() -> Int {\n'
                               'several_held[0] = shared D()\nreturn 1\n}',
                               'v = pick_late(several_held[0], change(), xs.view())'),
    'operand_of_round_kept': ('var many: [shared D] = [shared D()]\nfunc change() -> Int {\n'
                              'many[0] = shared D()\nreturn 1\n}',
                              'for q in many { v = pick_late(q, change(), xs.view()) }'),
    'loop_over_copy_in_round': ('var rows: [[shared D; 1]] = [[shared D()]]\n'
                                'func change() { rows[0][0] = shared D() }',
                                f'for r in rows {{\nfor q in r {{\nchange()\n{TAKE}\n}}\n}}'),
    'receiver_kept_for_call': ('', 'v = desk.see(new_desk(), xs.view())'),
    'loop_over_copy_of_array': ('', f'for d in row {{\nrenew_row()\n{TAKE}\n}}'),
    'loop_over_copy_left_by_break': ('', f'for d in row {{\nrenew_row()\n{TAKE}\nbreak\n}}'),
    'loop_over_copy_of_bounded': ('', f'for d in cells {{\nclear_cells()\n{TAKE}\n}}'),
    'loop_over_copy_behind_handle': ('', f'for d in desk.row {{\nval n = new_desk()\n{TAKE}\n}}'),
    'copy_block_ends_other': (RENEWS, block('val r = Renews(1)\nval d = held\nval e = r')),
    'copy_block_of_element': (RENEWS, block('val r = [Renews(1)]\nval d = held\nval e = r[0]')),
    'copy_block_of_payload': (RENEWS + '\nenum R { Of(Renews), Not }',
                              f'val r = R.Of(Renews(1))\nif true {{\nval d = held\nmatch r {{\n'
                              f'Of(e) -> {{ {TAKE} }}\nNot -> {{ }}\n}}\n}}'),
    'in_target': ('', 'var m = [false]\nm[count_of(D())] = note(v, xs.view())'),
    'before_try': ('func use(d: D, b: Bool, n: Int) -> Int { return n }\n'
                   'func f() -> Result[Int, String] {\nvar v = other.view()\n'
                   'defer println(v[0].upper())\n'
                   'val q = use(D(), note(v, xs.view()), try fails())\nv = other.view()\n'
                   'return Result.Ok(q)\n}', 'if f().is_err() { println("none") }'),
    'arm_lends_replaced_list': ('var e: Kept = Kept.Three([D()])\nfunc change() { e = Kept.Four }',
                                f'match e {{\nThree(d) -> {{\nchange()\n{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'arm_lends_replaced_iface': ('var e: Kept = Kept.Two(D())\nfunc change() { e = Kept.Four }',
                                 f'match e {{\nTwo(d) -> {{\nchange()\n{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'arm_lends_replaced_by_lambda': ('func run(f: func() -> Void) { f() }',
                                     'var e = Kept.Three([D()])\nmatch e {\nThree(d) -> {\n'
                                     f'run(func() {{ e = Kept.Four }})\n{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'initializer_of_global': ('func count() -> Int {\nvar v = other.view()\n' + block('val d = D()')
                              + '\nreturn v[0].len()\n}\nval g = count()', 'println("{g}")'),
}

# what the block does, the variable, the view, a read of it
VIEWS = {
    'text': ('text = name(8)', 'plain.bytes()', 'text.bytes()', 'println("{w[0]} {w[3]}")'),
    'element': ('shelves[0].items = [name(5)]', 'other.view()', 'shelves[0].items.view()',
                'println(w[0].upper())'),
    'function_value': ('stored()', 'other.view()', 'xs.view()', 'println(w[0].upper())'),
    'iface_method': ('var a: Act = Grower()\n        a.act()', 'other.view()', 'xs.view()',
                     'println(w[0].upper())'),
}

CALLERS = {
    'inner_block': ('func f(l: [String]) {\nvar v = other.view()\nif true {\nval d = D()\n'
                    'v = l.view()\n}\nprintln(v[0].upper())\n}', 'f(xs)'),
    'returned': ('func f(l: [String]) -> View[String] {\nval d = D()\nreturn l.view()\n}', 'v = f(xs)'),
    'returned_beside_temporary': ('func f(l: [String]) -> View[String] {\nreturn pick(D(), l.view())\n}',
                                  'v = f(xs)'),
    'returned_from_loop': ('func f(l: [String]) -> View[String] {\nfor d in several() { '
                           'return l.view() }\nreturn l.view()\n}', 'v = f(xs)'),
    'left_in_parameter': ('func f(var o: View[String], l: [String]) {\nval d = D()\no = l.view()\n}',
                          'f(v, xs)'),
}

# what the block does, declarations, the statements of main
# Values the generated code ends since #2393, #3180, #1656, #1930 and #3172, and
# an element or an argument that is held for the call around the temporary
# (#3081).
IFACES = 'var fixed: [Step; 2] = [D(), D()]\n'
ELEMENTS = ('object P {\nvar tag: String\ninit() { self.tag = name(4) }\n}\nvar ps: [P] = [P(), P()]\n'
            'func more() { for i in range(100) { ps.push(P()) } }\n'
            'object Ender {\nvar n: Int\ninit() { self.n = 0 }\ndrop { more() }\n}\n'
            'func n_of(e: Ender) -> Int { return e.n }\n'
            'func show(p: *P, k: Int) { println(p.tag) }\n')
OTHERS.update({
    'copy_of_heap': ('', 'val h = heap D()\n' + block('val d = h') + '\nprintln(v[0].upper())\nfree h'),
    'heap_in_list': ('', 'val h = heap D()\n' + block('val l = [h]') + '\nprintln(v[0].upper())\nfree h'),
    'nocopy_to_optional': ('func opt(d: N?, w: View[String]) -> View[String] { return w }',
                           'v = opt(N(), xs.view())'),
    'converted_field': ('object Slot {\nvar s: Step\ninit() { self.s = D() }\n}', block('val s = Slot()')),
    'type_arm_copied': (IFACES, 'val f = fixed.view()\nmatch f[0] {\nD(d) -> {\nval e = d\n'
                        f'{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'type_arm_captured': (IFACES, 'val f = fixed.view()\nmatch f[0] {\nD(d) -> {\n'
                          f'val g = func() -> Int {{ return d.n }}\n{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'element_held_over_argument': (ELEMENTS, 'val p = ps.view()\nshow(p[0], n_of(Ender()))'),
})

CLEAN = {
    'match_through_view_of_name': ('grow()', STAND, 'val s = stands()\n' + matched('s.es.view()[0]')),
    'match_through_view_index': ('grow()', STAND, 'val s = stands()\n' + matched('s.es.view()[count_of(D())]')),
    'match_through_view_beside': ('grow()', STAND,
                                  'val s = stands()\n' + matched('from(s.es.view(), count_of(D()))[0]')),
    'match_through_pointer_of_name': ('grow()', STAND, 'val b = Box(Case())\n' + matched('b.unwrap().e')),
    'match_through_view_taken_after': ('grow()', STAND, 'match stands().es.view()[0] {\nHas(_) -> { }\n'
                                       'else -> { }\n}\n' + TAKE),
    'taken': ('grow()', '', block('val d: Step = D()\nsink(d.take())')),
    'taken_on_every_path': ('grow()', '', block('val d: Step = D()\nif xs.len() > 90 { sink(d.take()) '
                                                '} else { sink(d.take()) }')),
    'taken_in_a_round': ('grow()', '', 'for i in range(2) {\nval d: Step = D()\nsink(d.take())\n'
                         + TAKE + '\n}'),
    'taken_in_lambda': ('grow()', 'func run(f: func() -> Void) { f() }',
                        'run(func() {\nvar v = xs.view()\n' + block('val d: Step = D()\nsink(d.take())')
                        + '\nprintln(v[0].upper())\n})'),
    'list_taken': ('grow()', '', block('var d = several()\nprintln("{d.take().len()}")')),
    'list_cleared': ('grow()', '', block('var d = several()\nd.clear()')),
    'map_cleared': ('grow()', '', block('var d: Map[Int, D] = Map()\nd.put(1, D())\nd.clear()')),
    'null': ('grow()', '', block('val d: D? = null')),
    'null_again': ('grow()', '', block('var d: D? = D()\nd = null')),
    'returned_value': ('grow()', 'func f(var o: View[String], l: [String]) -> D {\nval d = D()\n'
                       'o = l.view()\nreturn d\n}', 'val r = f(v, other)\nv = xs.view()'),
    'quiet_implementor': ('grow()', '', block('val d: Step = Quiet()')),
    'freed': ('grow()', '', block('val d = heap D()\nfree d')),
    'leaked': ('grow()', '', 'if true {\nval d = heap Quiet()\nleak d\nval e = shared Quiet()\n'
               + TAKE + '\n}'),
    'lock_guard': ('grow()', '', 'val m = Mutex(D())\n' + block('val g = m.lock()')),
    'function_by_name': ('grow()', '', block('val f = make')),
    'lambda_without_block': ('grow()', '', block('val f = func() -> Int { return 1 }')),
    'second_name_of_val': ('grow()', '', 'val h = shared D()\n' + block('val d = h')),
    'ends_later': ('grow()', '', 'val d = D()\nif true { ' + TAKE + ' }'),
    'another_list': ('grow()', '', 'if true {\nval d = D()\nv = other.view()\n}'),
    'read_in_block': ('grow()', '', 'if true {\nval d = D()\n' + TAKE + '\nprintln(v[0].upper())\n'
                      'v = other.view()\n}'),
    'read_by_defer': ('grow()', '', 'val d = D()\n' + TAKE + '\ndefer println(v[0].upper())'),
    'block_changes_itself': ('self.n = 2', '', block('val d = D()')),
    'arm_lends_nocopy': ('grow()', '', f'val e = Kept.One(N())\nmatch e {{\nOne(d) -> {{ {TAKE} }}\n'
                         'else -> { }\n}'),
    'arm_lends_iface': ('grow()', '', f'val e = Kept.Two(D())\nmatch e {{\nTwo(d) -> {{ {TAKE} }}\n'
                        'else -> { }\n}'),
    'arm_lends_list': ('grow()', '', f'val e = Kept.Three([D()])\nmatch e {{\nThree(d) -> {{ {TAKE} }}\n'
                       'else -> { }\n}'),
    'arm_copies_nothing': ('grow()', '', f'val e = E.Has(D())\nmatch e {{\nHas(_) -> {{ {TAKE} }}\n'
                           'None -> { }\n}'),
    'round_of_list': ('grow()', '', f'val l = several()\nfor d in l {{ {TAKE} }}'),
    'round_of_array': ('grow()', '', f'val l: [D; 2] = [D(), D()]\nfor d in l {{ {TAKE} }}'),
    'round_of_map_lends': ('grow()', '', 'var m: Map[Int, Step] = Map()\nm.put(1, D())\n'
                           f'for (k, d) in m {{ {TAKE} }}'),
    'between_rounds_over_temporary': ('grow()', '', 'for d in several() {\nprintln(v[0].upper())\n'
                                      f'{TAKE}\n}}\nv = other.view()'),
    'argument_lent': ('grow()', '', 'val d = D()\nval l = several()\nv = pick(d, xs.view())\n'
                      'v = pick(l[0], xs.view())\nv = pick(l.get(0), xs.view())'),
    'condition_over_before': ('grow()', '', 'if make().ok() { ' + TAKE + ' }'),
    'second_name_of_element': ('grow()', '', 'var l = [shared D()]\nfor h in l {\n' + block('val d = h') + '\n}'),
    'second_name_of_payload': ('grow()', 'enum H { Of(shared D), Not }',
                               'val e = H.Of(shared D())\nmatch e {\nOf(h) -> {\n' + block('val d = h')
                               + '\n}\nNot -> { }\n}'),
    'second_name_of_parameter': ('grow()', 'func f(h: shared D) {\nvar v = other.view()\n'
                                 + block('val d = h') + '\nprintln(v[0].upper())\n}',
                                 'val h = shared D()\nf(h)'),
    'capture_of_handle': ('grow()', '', 'val h = shared D()\n'
                          + block('val f = func() -> Int { return h.n }')),
    'capture_of_variable': ('grow()', '', 'var h = shared D()\n'
                            + block('val f = func() -> Int { return h.n }\nh = shared D()')),
    'arm_lends_replaced_variable': ('grow()', '', 'var e = Kept.Three([D()])\nmatch e {\nThree(d) -> {\n'
                                    f'e = Kept.Four\n{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'operand_still_held': ('grow()', 'func three() -> Int { return 3 }',
                           'v = pick_late(held, three(), xs.view())'),
    'operand_of_val': ('grow()', '', 'val h = held\nv = pick_late(h, renew(), xs.view())'),
    'loop_over_unchanged_array': ('grow()', 'func three() -> Int { return 3 }',
                                  f'for d in row {{\nprintln("{{three()}}")\n{TAKE}\n}}'),
    'operand_of_round_still_held': ('grow()', 'func three() -> Int { return 3 }',
                                    'val many = [shared D()]\n'
                                    'for q in many { v = pick_late(q, three(), xs.view()) }'),
    'copy_block_beside_val': ('grow()', RENEWS, 'val h = held\n' + block('val r = Renews(1)\nval d = h\nval e = r')),
    'number_of_temporary': ('grow()', '', f'for i in range(count_of(D()) + 2) {{ {TAKE} }}'),
    'match_on_number': ('grow()', '', f'match several().len() {{\n2 -> {{ {TAKE} }}\nelse -> {{ }}\n}}'),
    'type_arm_lent': ('grow()', IFACES, 'val f = fixed.view()\nmatch f[0] {\nD(d) -> {\nprintln("{d.n}")\n'
                      f'{TAKE}\n}}\nelse -> {{ }}\n}}'),
    'nocopy_to_optional_local': ('grow()', 'func opt(d: N?, w: View[String]) -> View[String] { return w }',
                                 'val d = N()\nv = opt(d, xs.view())\nprintln(v[0].upper())'),
    'heap_never_freed': ('grow()', '', block('val h = heap D()')),
    'caller_gives_another': ('grow()', CALLERS['inner_block'][0], 'f(other)'),
}

OFF = ['--borrow-check=off']
MODES = (OFF, ['--borrow-check=on'], ['--borrow-check=strict'])

WRONG, CALLER, RIGHT = 'wrong', 'caller', 'right'

# what a program says that stops at a change under a pinned view
STOP = 'changed while a view of it is in use'


def program(change, top, body):
    return PROGRAM.replace('@CHANGE', change).replace('@TOP', top).replace('@BODY', body)


def cells():
    """(name, source, what it is)"""
    for name, local in LOCALS.items():
        yield 'local__' + name, program('grow()', '', block(local)), WRONG
    for name, body in LEAVES.items():
        yield 'leave__' + name, program('grow()', '', body), WRONG
    for name, (top, body) in OTHERS.items():
        yield 'other__' + name, program('grow()', top, body), WRONG
    for name, (change, first, view, use) in VIEWS.items():
        for kind, local in (('object', 'val d = D()'), ('iface', 'val d: Step = D()'),
                            ('list', 'val d = [D()]')):
            body = f'var w = {first}\nif true {{\n{local}\nw = {view}\n}}\n{use}'
            yield f'view__{name}__{kind}', program(change, '', body), WRONG
    for name, (top, body) in CALLERS.items():
        yield 'caller__' + name, program('grow()', top, body), CALLER
    for name, parts in CLEAN.items():
        yield 'clean__' + name, program(*parts), RIGHT


def run_cell(job):
    ironc, work, name, source, what = job
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(source)
    for mode in MODES:
        r = subprocess.run([ironc, 'check', *mode, path], capture_output=True, timeout=300)
        text = (r.stdout + r.stderr).decode(errors='replace')
        codes = {line[6:11] for line in text.splitlines() if line.startswith('error[')}
        if 'pointer' in name and mode != OFF:
            # (checked code may not hold the unchecked pointer of unwrap())
            if 'E0374' not in codes:
                return name, f'check {" ".join(mode)}: no E0374, {codes}'
            if what == RIGHT and codes == {'E0374'}:
                continue
            codes.discard('E0374')
        wrong = what == WRONG or (what == CALLER and mode != OFF)
        if codes != ({'E0377'} if wrong else set()) or (r.returncode != 0) != wrong:
            return name, f'check {" ".join(mode)}: exit {r.returncode}, {codes}\n{text[-1200:]}'
    if not shutil.which('valgrind'):
        return name, None
    binary = os.path.join(work, name + '.bin')
    # (--no-borrow-check leaves out the errors of every build as well)
    build = ['--no-borrow-check'] if what == WRONG else OFF
    r = subprocess.run([ironc, 'build', *build, path, '-o', binary], capture_output=True, timeout=600)
    if r.returncode != 0:
        return name, 'build: ' + (r.stdout + r.stderr).decode(errors='replace')[-1200:]
    r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', binary],
                       capture_output=True, timeout=300)
    os.remove(binary)
    text = (r.stdout + r.stderr).decode(errors='replace')
    stopped = r.returncode != 0 and STOP in text
    if what == WRONG and 'Invalid read' not in text and not stopped:
        return name, f'rejected, and it runs clean without the rule (exit {r.returncode})\n{text[-1200:]}'
    if what == CALLER and (r.returncode == 0 or 'Invalid read' in text):
        return name, f'an unchecked build does not stop it (exit {r.returncode})\n{text[-1200:]}'
    if what == RIGHT and r.returncode != 0:
        return name, f'accepted, and it is not clean (exit {r.returncode})\n{text[-1200:]}'
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    a = ap.parse_args()
    work = a.keep or tempfile.mkdtemp(prefix='scope_end_drop_view_')
    os.makedirs(work, exist_ok=True)
    jobs = [(a.ironc, work, name, source, what) for name, source, what in cells() if a.only in name]
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, detail in ex.map(run_cell, jobs):
            if detail:
                failures.append(name)
                print(f'FAIL {name}: {detail}\n')
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    if failures or not jobs:
        print(f'scope_end_drop_view_matrix: {len(failures)} failures in {len(jobs)} programs')
        return 1
    note = '' if shutil.which('valgrind') else ', no valgrind'
    print(f'scope_end_drop_view_matrix OK ({len(jobs)} programs{note})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
