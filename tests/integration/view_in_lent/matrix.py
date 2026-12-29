#!/usr/bin/env python3
"""A view of something in a list of a value lent by value (#2966).

A function that is given a value by value has the lists of its caller: the
call keeps what the value owns itself (a String), and pins its lists, and
keeps no element of one of them. `func use(e: El) { val b =
e.items[0].bytes(); change(); b }` read the String that `change` had
released when it replaced `rows[k].items[0]`: accepted by a build without the checker,
and by the checker too when the value was the variable of a loop. It is
E0377 on every build now.

Three parts.

  parts   every shape of a view in the value by every change of the value by
          three ways the value is given (an element, the variable of a loop
          over the list, of a loop over a view of it)
  routes  one shape by the ways the value, the view and the change reach
          each other: chains of calls, methods, interfaces, narrowing, a
          `var` parameter, a handle, functions given by name and lambdas,
          the stages of the runtime, a loop of the callee

  nocopy  a `nocopy` object given by value, which the call keeps nothing of
          and pins none of: every view by every change by six ways it is given

What a cell must do:

  reject  E0377 with the checker off, with `--borrow-check=on` and with
          `strict`; built with `--no-borrow-check` it makes an invalid read
          under valgrind, or is stopped where it writes into what the call
          reads (#2876), which is what makes the rejection a right one
  stops   a check with the checker off accepts it and the build stops, at a pin or at that
          write, with no invalid read before
  runs    a check with the checker off accepts it and the build runs to its end with no
          invalid read
  quiet   accepted, and it runs or stops, with no invalid read
  refuse  E0377 in the three modes, though this program reads no freed memory

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--part K/N]

--stride N builds and runs every Nth program and checks the verdicts of all.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Leaf {
    var label: String
    init(i: Int) { self.label = name(i) }
}
object El {
    var label: String
    var items: [String]
    var leaves: [Leaf]
    var grid: [[Int]]
    var fixed: [String; 2]
    var leaf: Leaf
    var bv: [String; <=4]
    var fl: [Leaf; 2]
    var lf: [[String; 2]]
    init(i: Int) {
        self.label = name(i)
        self.items = [name(i)]
        self.leaves = [Leaf(i)]
        self.grid = [[i, 2, 3]]
        self.fixed = [name(i), name(i)]
        self.leaf = Leaf(i)
        self.bv = [name(i)]
        self.fl = [Leaf(i), Leaf(i)]
        self.lf = [[name(i), name(i)]]
    }
}
var rows: [El] = [El(1), El(2)]
'''

# The view and what is read of it.
SHAPES = {
    'string_of_list': ('e.items[0].bytes()', 'b.to_string()'),
    'string_of_object_of_list': ('e.leaves[0].label.bytes()', 'b.to_string()'),
    'list_of_list': ('e.grid[0].view()', 'b[0]'),
    'string_of_array_of_list': ('e.lf[0][1].bytes()', 'b.to_string()'),
    'array_of_list': ('e.lf[0].view()', 'b[1]'),
    'list': ('e.items.view()', 'b[0]'),
    'list_of_objects': ('e.leaves.view()', 'b[0].label'),
    'string': ('e.label.bytes()', 'b.to_string()'),
    'string_of_array': ('e.fixed[1].bytes()', 'b.to_string()'),
    'string_of_object_of_array': ('e.fl[1].label.bytes()', 'b.to_string()'),
    'string_of_object': ('e.leaf.label.bytes()', 'b.to_string()'),
    'string_of_bounded': ('e.bv[0].bytes()', 'b.to_string()'),
}
CHANGES = {
    'element': ['rows[0].items[0] = name(11)', 'rows[0].leaves[0].label = name(11)',
                'rows[0].grid[0] = [9, 9, 9]', 'rows[0].lf[0][1] = name(11)'],
    'object': ['rows[0].leaves[0] = Leaf(11)', 'rows[0].lf[0] = [name(11), name(12)]'],
    'inner_grows': ['for k in range(100) { rows[0].grid[0].push(k) }'],
    'plain': ['rows[0].label = name(11)', 'rows[0].leaf = Leaf(11)', 'rows[0].fixed[1] = name(11)',
              'rows[0].fl[1] = Leaf(11)', 'rows[0].bv[0] = name(11)'],
    'lists': ['rows[0].items = [name(11)]', 'rows[0].leaves = [Leaf(11)]',
              'rows[0].grid = [[9, 9]]', 'rows[0].lf = [[name(11), name(12)]]'],
    'whole': ['rows[0] = El(11)'],
    'nothing': ['println("nothing {rows[0].label}")'],
}
GIVEN = {
    'element': 'use(rows[0])',
    'loop': 'for r in rows { use(r) }',
    'loop_view': 'for r in rows.view() { use(r) }',
}
# The change frees what the view reads. (A build stops where it writes into an
# element the call reads, #2876.)
FREED = {
    ('string_of_list', 'element'),
    ('string_of_object_of_list', 'element'), ('string_of_object_of_list', 'object'),
    ('list_of_list', 'element'), ('list_of_list', 'inner_grows'),
    ('string_of_array_of_list', 'element'), ('string_of_array_of_list', 'object'),
}


def parts():
    for shape, (view, read) in SHAPES.items():
        for change, lines in CHANGES.items():
            for given, call in GIVEN.items():
                want = ('reject' if (shape, change) in FREED
                        else 'runs' if change in ('plain', 'nothing') else 'stops')
                body = '\n    '.join(lines)
                yield f'parts-{shape}-{change}-{given}', want, HEAD + f'''func change() {{
    {body}
}}
func use(e: El) {{
    val b = {view}
    change()
    println("read {{{read}}}")
}}
func main() {{
    {call}
    println("end")
}}
'''


ROUTES_HEAD = HEAD + '''object Deep {
    var els: [El]
    init(i: Int) { self.els = [El(i)] }
}
interface Shape {
    readonly func area() -> Int
}
object Poly impl Shape {
    var xs: [String]
    init(i: Int) { self.xs = [name(i)] }
    readonly func area() -> Int { return 1 }
}
object Quad impl Shape {
    var a: Int
    init(i: Int) { self.a = i }
    readonly func area() -> Int { return self.a }
}
var deep: [Deep] = [Deep(1), Deep(2)]
var one: El = El(3)
var arr: [El; 2] = [El(1), El(2)]
var grid: [[String]] = [[name(1)], [name(2)]]
var polys: [Poly] = [Poly(1)]
func make() -> [El] { return [El(1), El(2)] }
func change() {
    rows[0].items[0] = name(11)
    rows[0].leaves[0].label = name(12)
}
func chdeep() { deep[0].els[0].items[0] = name(11) }
func chgrid() { grid[0][0] = name(11) }
func same() { println("same {rows[0].label}") }
func firstv(v: View[String]) -> View[UInt8] { return v[0].bytes() }
'''


def callee(change='change()', view='e.items[0].bytes()', params='e: El', head='func use',
           ret='', tail=''):
    return (f'{head}({params}){ret} {{\n    val b = {view}\n    {change}\n'
            f'    println("read {{b.to_string()}}")\n{tail}}}\n')


USE = callee()
RUNS = 'f: func() -> Void'
EACH = 'func each(xs: [El], f: func(El) -> Void) { for x in xs { f(x) } }\n'
LAMBDA = callee(head='func')
RUN = 'func run(f: func() -> Void) { f() }\n'
BOOK = '''object Bk {
    var els: [El]
    init() { self.els = make() }
    func ch() { self.els[0].items[0] = name(9) }
''' + callee('self.ch()') + '''    func go() { for e in self.els { self.use(e) } }
    func goi() { self.use(self.els[0]) }
}
'''
IS = 'func use(s: Shape) {\n    if s is Poly {\n        val b = s.xs[0].bytes()\n' \
     '        polys[0].xs[0] = name(9)\n        println("read {b.to_string()}")\n    }\n}\n'
MATCH = 'func use(s: Shape) {\n    match s {\n        Poly(p) -> {\n' \
        '            val b = p.xs[0].bytes()\n            polys[0].xs[0] = name(9)\n' \
        '            println("read {b.to_string()}")\n        }\n' \
        '        Quad(q) -> println("{q.a}")\n    }\n}\n'
MIDS = 'func mid(s: Shape) { use(s) }\n'
RECV = '''object Rc {
    var s: String
    var els: [String]
    init(i: Int) {
        self.s = name(i)
        self.els = [name(i)]
    }
    readonly func plain() -> Int {
        val b = self.s.bytes()
        val k = chs()
        return k + Int(b[0])
    }
    readonly func inner() -> Int {
        val b = self.els[0].bytes()
        val k = che()
        return k + Int(b[0])
    }
}
var rcs: [Rc] = [Rc(1)]
func chs() -> Int {
    rcs[0].s = name(9)
    return 1
}
func che() -> Int {
    rcs[0].els[0] = name(9)
    return 1
}
'''
LOOP = 'for r in rows { %s }'

ROUTES = [
    # what is given
    ('list', 'reject', callee(params='v: [String]', view='v[0].bytes()'), 'use(rows[0].items)'),
    ('list_in_loop', 'reject', callee(params='v: [String]', view='v[0].bytes()'), LOOP % 'use(r.items)'),
    ('list_of_objects', 'reject', callee('rows[0].label = name(11)', 'v[0].label.bytes()', 'v: [El]'),
     'use(rows)'),
    ('row_of_grid', 'reject', callee('chgrid()', 'v[0].bytes()', 'v: [String]'),
     'for row in grid { use(row) }'),
    ('grid', 'reject', callee('chgrid()', 'v[0][0].bytes()', 'v: [[String]]'), 'use(grid)'),
    ('global_object', 'reject', callee('one.items[0] = name(11)'), 'use(one)'),
    ('array_in_loop', 'reject', callee('arr[0].items[0] = name(11)'), 'for r in arr { use(r) }'),
    ('optional', 'reject', 'func use(e: El?) {\n    if e != null {\n        val b = e.items[0].bytes()\n'
     '        change()\n        println("read {b.to_string()}")\n    }\n}\n', LOOP % 'use(r)'),
    ('generic', 'reject', callee(head='func use[T]', params='x: T, e: El'), LOOP % 'use(1, r)'),
    ('copy', 'runs', USE, LOOP % 'use(r.copy())'),
    ('local_list', 'runs', USE, 'val l = make()\n    for r in l { use(r) }'),
    ('array_of_lists_is_copied', 'runs',
     'var ga: [[String]; 2] = [[name(1)], [name(2)]]\n' +
     callee('ga[0][0] = name(9)', 'v[0][0].bytes()', 'v: [[String]; 2]'), 'use(ga)'),
    # chains
    ('chain', 'reject', USE + 'func mid(e: El) { use(e) }\n', LOOP % 'mid(r)'),
    ('chain_of_list', 'reject', USE + 'func mid(xs: [El]) { use(xs[0]) }\n', 'mid(rows)'),
    ('chain_of_loop', 'reject', USE + 'func mid(xs: [El]) { for x in xs { use(x) } }\n', 'mid(rows)'),
    ('chain_of_view', 'reject', USE + 'func mid(xs: View[El]) { use(xs[0]) }\n', 'mid(rows.view())'),
    ('chain_gives_view', 'reject', callee(params='v: View[String]', view='v[0].bytes()') +
     'func mid(e: El) { use(e.items.view()) }\n', LOOP % 'mid(r)'),
    ('chain_gives_bytes', 'reject', 'func use(b: View[UInt8]) {\n    change()\n'
     '    println("read {b.to_string()}")\n}\nfunc mid(e: El) { use(e.items[0].bytes()) }\n',
     LOOP % 'mid(r)'),
    ('chain_deep', 'reject', callee('chdeep()') + 'func mid(d: Deep) { for e in d.els { use(e) } }\n',
     'for d in deep { mid(d) }'),
    ('chain_gives_string', 'stops', callee(params='s: String', view='s.bytes()') +
     'func mid(e: El) { use(e.items[0]) }\n', LOOP % 'mid(r)'),
    ('chain_gives_object', 'stops', callee(params='s: Leaf', view='s.label.bytes()') +
     'func mid(e: El) { use(e.leaves[0]) }\n', LOOP % 'mid(r)'),
    ('chain_list_replaced', 'stops', callee('deep[0].els[0].items = [name(4)]') +
     'func mid(d: Deep) { use(d.els[0]) }\n', 'mid(deep[0])'),
    ('chain_object_replaced', 'stops', callee('deep[0].els[0] = El(4)') +
     'func mid(d: Deep) { use(d.els[0]) }\n', 'mid(deep[0])'),
    # who holds the view
    ('method', 'reject', 'object T {\n    var n: Int\n    init(n: Int) { self.n = n }\n' + USE + '}\n',
     'var t = T(1)\n    ' + LOOP % 't.use(r)'),
    ('init', 'reject', 'object T {\n    var n: Int\n' + callee(head='init', tail='    self.n = 1\n') +
     '}\n', 'for r in rows {\n        val t = T(r)\n        println("{t.n}")\n    }'),
    ('interface', 'reject', 'interface U { func use(e: El) }\nobject T impl U {\n    var n: Int\n'
     '    init(n: Int) { self.n = n }\n' + USE + '}\nfunc go(var u: U) { for r in rows { u.use(r) } }\n',
     'var u: U = T(1)\n    go(u)'),
    ('bound_function', 'reject', USE, 'val u = use\n    ' + LOOP % 'u(r)'),
    ('bound_lambda', 'reject', '', 'val u = ' + LAMBDA + '    ' + LOOP % 'u(r)'),
    ('given_function', 'reject', USE + EACH, 'each(rows, use)'),
    ('given_lambda', 'reject', EACH, 'each(rows, ' + LAMBDA.rstrip() + ')'),
    ('given_function_quiet', 'runs', callee('same()') + EACH, 'each(rows, use)'),
    ('map', 'reject', '', 'val z = rows.map(' +
     callee(head='func', ret=' -> Int', tail='    return 1\n').rstrip() + ')\n    println("{z.len()}")'),
    ('filter_function', 'reject', callee(ret=' -> Bool', tail='    return true\n'),
     'val z = rows.filter(use)\n    println("{z.len()}")'),
    ('reduce', 'reject', '', 'val z = rows.reduce(0, ' +
     callee(head='func', params='a: Int, e: El', ret=' -> Int', tail='    return a + 1\n').rstrip() +
     ')\n    println("{z}")'),
    ('for_each', 'reject', '', 'rows.forEach(' + LAMBDA.rstrip() + ')'),
    ('for_each_function', 'reject', USE, 'rows.forEach(use)'),
    ('for_each_of_parameter', 'reject', USE + 'func each(xs: [El]) { xs.forEach(use) }\n', 'each(rows)'),
    ('for_each_strings', 'runs', '', 'rows[0].items.forEach(' +
     callee(head='func', params='s: String', view='s.bytes()').rstrip() + ')'),
    ('for_each_plain', 'runs', '', 'rows.forEach(' +
     callee('rows[0].label = name(11)', 'e.label.bytes()', head='func').rstrip() + ')'),
    ('for_each_local', 'runs', '', 'val l = make()\n    l.forEach(' + LAMBDA.rstrip() + ')'),
    ('for_each_list_replaced', 'stops', '', 'rows.forEach(' +
     callee('rows[0].items = [name(5)]', head='func').rstrip() + ')'),
    # an object in an interface value
    ('narrowed', 'reject', IS, 'use(polys[0])'),
    ('narrowed_in_loop', 'reject', IS, 'for p in polys { use(p) }'),
    ('narrowed_chain', 'reject', IS + MIDS, 'for p in polys { mid(p) }'),
    ('matched', 'reject', MATCH, 'use(polys[0])'),
    ('matched_in_loop', 'reject', MATCH, 'for p in polys { use(p) }'),
    ('matched_chain', 'reject', MATCH + MIDS, 'for p in polys { mid(p) }'),
    # a readonly receiver
    ('receiver_inner', 'reject', RECV + 'func use(v: [Rc]) { println("{v[0].inner()}") }\n', 'use(rcs)'),
    ('receiver_plain', 'runs', RECV + 'func use(v: [Rc]) { println("{v[0].plain()}") }\n', 'use(rcs)'),
    # who makes the change
    ('function_given', 'reject', callee('f()', params='e: El, ' + RUNS), LOOP % 'use(r, change)'),
    ('lambda_given', 'reject', callee('f()', params='e: El, ' + RUNS),
     LOOP % 'use(r, func() { change() })'),
    ('function_given_quiet', 'runs', callee('f()', params='e: El, ' + RUNS), LOOP % 'use(r, same)'),
    ('stored_function', 'reject', 'var cb: func() -> Void = change\n' + callee('cb()'), LOOP % 'use(r)'),
    ('local_lambda', 'reject', callee('val f = func() { change() }\n    f()'), LOOP % 'use(r)'),
    ('interface_change', 'reject', 'interface U { func ch() }\nobject T impl U {\n    var n: Int\n'
     '    init(n: Int) { self.n = n }\n    func ch() { change() }\n}\n' +
     callee('u.ch()', params='e: El, var u: U'), 'var t: U = T(1)\n    ' + LOOP % 'use(r, t)'),
    ('var_parameter', 'reject', callee('xs[0].items[0] = name(9)', params='e: El, var xs: [El]'),
     'var l = make()\n    use(l[0], l)'),
    ('var_parameter_in_loop', 'reject', callee('xs[0].items[0] = name(9)', params='e: El, var xs: [El]'),
     'var l = make()\n    for x in l { use(x, l) }'),
    ('var_parameter_element', 'reject', callee('x.items[0] = name(9)', params='e: El, var x: El'),
     'var l = make()\n    use(l[0], l[0])'),
    ('captured_local', 'reject', callee('f()', params='e: El, ' + RUNS),
     'var l = make()\n    for x in l { use(x, func() { l[0].items[0] = name(9) }) }'),
    ('receiver_in_loop', 'reject', BOOK, 'var b = Bk()\n    b.go()'),
    ('receiver_element', 'reject', BOOK, 'var b = Bk()\n    b.goi()'),
    ('shared_handle', 'reject', BOOK + callee('k.els[0].items[0] = name(9)', params='e: El, k: shared Bk'),
     'val k = shared Bk()\n    for e in k.els { use(e, k) }'),
    ('later_operand', 'reject', 'func ch() -> Int {\n    change()\n    return 1\n}\n'
     'func both(b: View[UInt8], n: Int) -> String { return "read {b.to_string()}" }\n'
     'func use(e: El) { println("{both(e.items[0].bytes(), ch())}") }\n', LOOP % 'use(r)'),
    ('deferred_read', 'reject', 'func show(b: View[UInt8]) { println("read {b.to_string()}") }\n'
     'func use(e: El) {\n    val b = e.items[0].bytes()\n    defer show(b)\n    change()\n}\n',
     LOOP % 'use(r)'),
    # where the view is taken and read
    ('returned_part', 'reject', callee(view='firstv(e.items.view())'), LOOP % 'use(r)'),
    ('round_of_callee', 'stops', 'func use(e: El) {\n    for l in e.leaves {\n        val b = l.label.bytes()\n'
     '        change()\n        println("read {b.to_string()}")\n    }\n}\n', LOOP % 'use(r)'),
    ('round_of_callee_deep', 'reject', 'func use(d: Deep) {\n    for e in d.els {\n'
     '        val b = e.items[0].bytes()\n        chdeep()\n        println("read {b.to_string()}")\n'
     '    }\n}\n', 'for d in deep { use(d) }'),
    ('loop_over_list', 'stops', 'func use(e: El) {\n    for s in e.items {\n        change()\n'
     '        println("read {s}")\n    }\n}\n', LOOP % 'use(r)'),
    ('captured_copy', 'stops', 'func run(f: func() -> Void) { f() }\nfunc use(e: El) {\n    run(func() {\n'
     '        val b = e.items[0].bytes()\n        change()\n        println("read {b.to_string()}")\n'
     '    })\n}\n', LOOP % 'use(r)'),
    ('before', 'stops', 'func use(e: El) {\n    change()\n    val b = e.items[0].bytes()\n'
     '    println("read {b.to_string()}")\n}\n', LOOP % 'use(r)'),
    ('after', 'stops', 'func use(e: El) {\n    val b = e.items[0].bytes()\n'
     '    println("read {b.to_string()}")\n    change()\n}\n', LOOP % 'use(r)'),
    ('no_view', 'stops', 'func use(e: El) {\n    change()\n    println("read {e.items[0]}")\n}\n',
     LOOP % 'use(r)'),
    ('bound_string', 'stops', 'func use(e: El) {\n    val s = e.items[0]\n    val b = s.bytes()\n'
     '    change()\n    println("read {b.to_string()}")\n}\n', LOOP % 'use(r)'),
    ('another_list', 'stops', callee('rows[0].leaves[0].label = name(9)'), LOOP % 'use(r)'),
    # A view taken outside the lambda is of the caller's value; an object
    # with an interface value in it is borrowed by a lambda that is only run.
    ('view_captured', 'reject', RUN + 'func use(e: El) {\n    val v = e.items.view()\n    run(func() {\n'
     '        val b = v[0].bytes()\n        change()\n        println("read {b.to_string()}")\n'
     '    })\n}\n', LOOP % 'use(r)'),
    ('borrowed_by_lambda', 'reject', RUN + 'object Wi {\n    var xs: [String]\n    var s: Shape\n'
     '    init() {\n        self.xs = [name(1)]\n        self.s = Quad(1)\n    }\n}\n'
     'var wi: [Wi] = [Wi()]\nfunc use(w: Wi) {\n    run(func() {\n        val b = w.xs[0].bytes()\n'
     '        wi[0].xs[0] = name(9)\n        println("read {b.to_string()}")\n    })\n}\n',
     'use(wi[0])'),
    ('captured_loop_variable', 'stops', RUN + 'func use(d: Deep) {\n    for e in d.els {\n'
     '        run(func() {\n            val b = e.items[0].bytes()\n            chdeep()\n'
     '            println("read {b.to_string()}")\n        })\n    }\n}\n', 'use(deep[0])'),
    # A function handed on to a stage, and one that runs under the view of a
    # lambda.
    ('handed_to_stage', 'reject', USE + 'func each(v: [El], f: func(El) -> Void) { v.forEach(f) }\n',
     'each(rows, use)'),
    ('handed_to_stage_twice', 'reject', USE + 'func each(v: [El], f: func(El) -> Void) { v.forEach(f) }\n'
     'func outer(v: [El], f: func(El) -> Void) { each(v, f) }\n', 'outer(rows, use)'),
    ('change_given_in_stage', 'reject', 'func each(v: [El], f: func() -> Void) {\n'
     '    v.forEach(func(e: El) {\n        val b = e.items[0].bytes()\n        f()\n'
     '        println("read {b.to_string()}")\n    })\n}\n', 'each(rows, change)'),
    ('change_given_in_lambda', 'reject', 'func with(e: El, g: func(El) -> Void) { g(e) }\n'
     'func each(v: [El], f: func() -> Void) {\n    with(v[0], func(e: El) {\n'
     '        val b = e.items[0].bytes()\n        f()\n        println("read {b.to_string()}")\n'
     '    })\n}\n', 'each(rows, change)'),
    ('harmless_given_in_stage', 'runs', 'func each(v: [El], f: func() -> Void) {\n'
     '    v.forEach(func(e: El) {\n        val b = e.items[0].bytes()\n        f()\n'
     '        println("read {b.to_string()}")\n    })\n}\n', 'each(rows, same)'),
    # A list given by itself, and an element of a list reached through a view:
    # no stop of a write knows these.
    ('list_captured', 'reject', RUN + 'func use(v: [El]) {\n    run(func() {\n'
     '        val b = v[0].items[0].bytes()\n        change()\n        println("read {b.to_string()}")\n'
     '    })\n}\n', 'use(rows)'),
    ('list_before', 'runs', 'func use(v: [String]) {\n    change()\n    val b = v[0].bytes()\n'
     '    println("read {b.to_string()}")\n    change()\n}\n', 'use(rows[0].items)'),
    ('list_bound_string', 'runs', 'func use(v: [String]) {\n    val s = v[0]\n    val b = s.bytes()\n'
     '    change()\n    println("read {b.to_string()}")\n}\n', 'use(rows[0].items)'),
    ('list_no_view', 'runs', 'func use(v: [String]) {\n    change()\n    println("read {v[0]}")\n}\n',
     'use(rows[0].items)'),
    ('list_beside_owner', 'reject', 'func use(h: [El], var d: Deep) {\n    val b = h[0].items[0].bytes()\n'
     '    d.els[0].items[0] = name(9)\n    println("read {b.to_string()}")\n}\n',
     'use(deep[0].els, deep[0])'),
    ('loop_over_bound_view', 'reject', callee('chdeep()'),
     'val v = deep[0].els.view()\n    for e in v { use(e) }'),
    # The round of a loop in a `readonly` method keeps what its variable reads.
    ('readonly_round', 'stops', """object Wo {
    var ws: [String]
    init() { self.ws = [name(1), name(2)] }
    readonly func first() -> UInt8 {
        var n = UInt8(0)
        for w in self.ws {
            val b = w.bytes()
            val k = chw()
            n = b[0]
        }
        return n
    }
}
var wo: [Wo] = [Wo()]
func chw() -> Int {
    wo[0].ws[0] = name(9)
    return 1
}
func use(w: Wo) { println("{w.first()}") }
""", 'use(wo[0])'),
]

# A `nocopy` object given by value is lent where it lies: the call keeps
# nothing of it and pins none of its lists. An array of fixed size of them is
# guarded, and the round of a loop keeps its variable, as a call keeps a value
# it can copy.
NC_HEAD = """nocopy object Nc {
    var s: String
    var xs: [String]
    init() {
        self.s = name(1)
        self.xs = [name(2)]
    }
}
object Un {
    var t: Nc
    init() { self.t = Nc() }
}
"""
NC_VIEWS = {'text': 's.bytes()', 'list': 'xs.view()', 'item': 'xs[0].bytes()'}
NC_CHANGES = {
    'text': 'G.s = name(9)', 'item': 'G.xs[0] = name(9)', 'list': 'G.xs = [name(9)]',
    'grow': 'for i in range(50) { G.xs.push(name(i)) }', 'value': 'G = Nc()'}
# kind: (type, value, parameter, its part, the part changed, how it is given, kept)
NC_KINDS = {
    'value': ('Nc', 'Nc()', 'Nc', 't', 'g', 'use(g)', False),
    'part': ('Un', 'Un()', 'Nc', 't', 'g.t', 'use(g.t)', False),
    'optional': ('Nc', 'Nc()', 'Nc?', 't', 'g', 'use(g)', False),
    'array': ('[Nc; 2]', '[Nc(), Nc()]', '[Nc; 2]', 't[0]', 'g[0]', 'use(g)', True),
    'loop': ('[Nc]', '[Nc(), Nc()]', 'Nc', 't', 'g[0]', 'for n in g { use(n) }', True),
    'loop_view': ('[Nc]', '[Nc(), Nc()]', 'Nc', 't', 'g[0]', 'for n in g.view() { use(n) }', True),
}


def nc_want(view, change, kept):
    if kept:
        if view == change == 'item':
            return 'reject'
        # A list that is pinned, a value that is guarded; an array of fixed
        # size is guarded for its Strings as well.
        return 'quiet'
    if change in ('text', 'item'):
        return 'reject' if view == change else 'runs'
    if change == 'grow':
        # (The bytes of a long String stay where they are when the list
        # moves; those of a short one do not: rejected, and not built.)
        return {'text': 'runs', 'list': 'reject', 'item': 'refuse'}[view]
    return 'reject' if change == 'value' or view != 'text' else 'runs'


def nocopy_parts():
    for kind, (ty, value, param, part, changed, given, kept) in NC_KINDS.items():
        for view, take in NC_VIEWS.items():
            for change, does in NC_CHANGES.items():
                guard = '    if t == null { return }\n' if param.endswith('?') else ''
                read = 'b[0]' if view == 'list' else 'b.to_string()'
                yield (f'nocopy-{kind}-{view}-{change}', nc_want(view, change, kept),
                       HEAD + NC_HEAD + f'var g: {ty} = {value}\nfunc ch() {{ '
                       f'{does.replace("G", changed)} }}\nfunc use(t: {param}) {{\n{guard}'
                       f'    val b = {part}.{take}\n    ch()\n    println("read {{{read}}}")\n}}\n'
                       f'func main() {{\n    {given}\n    println("end")\n}}\n')


def programs():
    yield from parts()
    yield from nocopy_parts()
    for name, want, decls, main in ROUTES:
        yield (f'routes-{name}', want,
               ROUTES_HEAD + decls + 'func main() {\n    ' + main + '\n    println("end")\n}\n')


def run(cmd, cwd, timeout=120):
    try:
        r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, errors='replace',
                           timeout=timeout, stdin=subprocess.DEVNULL)
    except subprocess.TimeoutExpired:
        return -1, 'timed out', ''
    return r.returncode, r.stdout, r.stderr


def check(ironc, workdir, name, want, text, build):
    """What is wrong with the cell; an empty list when nothing is."""
    where = os.path.join(workdir, name)
    os.makedirs(where, exist_ok=True)
    with open(os.path.join(where, 'p.iron'), 'w') as f:
        f.write(text)
    wrong = []
    for mode in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']):
        code, out, err = run([ironc, 'check', *mode, 'p.iron'], where)
        found = set(re.findall(r'error\[(E\d+)', out + err))
        said = ' '.join(mode) or 'a check with the checker off'
        if want in ('reject', 'refuse'):
            if code == 0 or found != {'E0377'}:
                wrong.append(f'{said}: {sorted(found) or "accepted"} instead of E0377')
        elif '--borrow-check=off' in mode and code != 0:
            wrong.append(f'{said} rejects it: {sorted(found)}')
        elif found - {'E0377'}:
            # (With the checker on, an operand that is lent is held to every
            # change of its place, also one that frees nothing here.)
            wrong.append(f'{said}: {sorted(found)}')
    if build and not wrong:
        code, out, err = run([ironc, 'build', '--no-borrow-check', 'p.iron', '-o', 'p.bin'], where)
        if code != 0:
            return [f'does not build: {(out + err)[:300]}']
        code, out, err = run(['valgrind', '-q', './p.bin'], where)
        invalid = len(re.findall(r'Invalid read|Invalid write|uninitialised', err))
        ended = code == 0 and 'end' in out.split('\n')
        if want == 'reject' and not invalid and ended:
            wrong.append('is rejected and runs to its end with no invalid read')
        if want not in ('reject', 'refuse') and invalid:
            wrong.append(f'is accepted and makes {invalid} invalid reads')
        if want == 'runs' and not ended:
            wrong.append(f'does not run to its end: {err[-200:]}')
        if want == 'stops' and ended:
            wrong.append('runs to its end instead of stopping')
    shutil.rmtree(where, ignore_errors=True)
    return wrong


def main():
    args = sys.argv[1:]
    paths, jobs, only, stride, part, listed = [], 4, '', 1, (0, 1), False
    while args:
        a = args.pop(0)
        if a == '-j':
            jobs = int(args.pop(0))
        elif a == '--only':
            only = args.pop(0)
        elif a == '--stride':
            stride = int(args.pop(0))
        elif a == '--part':
            part = tuple(int(x) for x in args.pop(0).split('/'))
        elif a == '--list':
            listed = True
        else:
            paths.append(a)
    cells = [c for c in programs() if only in c[0]]
    if listed:
        for name, want, _ in cells:
            print(want, name)
        return 0
    ironc, workdir = os.path.abspath(paths[0]), os.path.abspath(paths[1])
    if stride and not shutil.which('valgrind'):
        print('view_in_lent_matrix SKIPPED: no valgrind')
        return 0
    todo = list(enumerate(cells))[part[0]::part[1]]
    with ThreadPoolExecutor(jobs) as pool:
        results = list(pool.map(
            lambda c: (c[1][0], check(ironc, workdir, *c[1], c[0] % stride == 0)), todo))
    bad = 0
    for name, wrong in results:
        for w in wrong:
            bad += 1
            print(f'FAIL {name}: {w}')
    built = sum(1 for i, _ in todo if i % stride == 0)
    print(f'{len(todo)} programs, {built} built and run, {bad} failures')
    print('view_in_lent_matrix ' + ('FAILED' if bad else 'OK'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
