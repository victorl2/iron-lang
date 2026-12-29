#!/usr/bin/env python3
"""A type match on a part of a value that is kept is lent the value (#2433).

A type match whose subject is read from a place and whose interface has an
implementor that is or holds a `nocopy` object is lent the value where it
lies (#2397): the binding of the match is neither copied nor dropped. The
subjects #2397 left as a copy that is dropped ran the `drop` block of the
object twice. This writes one program for every combination that makes
sense of

  reach   how the subject is reached (REACHES below): a part of a
          parameter of object type, of a named function and of a lambda,
          called by name, through a function value and by a stage of a
          list; a part of the binding of an arm of an enum match on a
          parameter, a temporary, the variable of a `for` loop (over a
          global list, a local list, a temporary, an array of fixed
          size), an element at a computed index, a field of a local read
          as one of its implementors
  kind    the implementor the place holds: one that holds a `nocopy`
          object in its bytes, with and without a buffer of its own, one
          kept in a cell that holds one, one that can be copied and owns
          a list and a String, one that owns nothing
  act     what the arm does before it reads the value it matched: nothing,
          replaces another place (a near miss), replaces the place the
          value is kept in, changes the object around it where it lies,
          grows the list it is an element of; or reads and leaves the
          function from inside the arm

checks each without the checker, builds it and runs it under valgrind. A
program that the unchecked mode accepts

  - never makes a memory error and runs no `drop` block twice;
  - ends normally when the arm changes nothing, changes another place or
    leaves early, prints the value it matched and drops every object it
    made once; the place is then replaced, changed where it lies and its
    list grown, which no pin or hold left behind may stop;
  - when the arm changes the place first, either ends the same way with
    the value it matched, or is stopped by the keep of the value (a
    message of the runtime, `iron: ...`) before the arm reads. Where the
    match can hold the place the value lies in, the program is not
    stopped (`runs` below): the element a loop variable is the bytes of,
    replaced by a function that is given the list; a place behind a
    handle, changed through another handle.

A combination the unchecked mode rejects is counted and not run (an arm
that assigns a local the match reads a view of, E0377, or adds to the
list its loop runs over, E0346).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept]

--stride N takes every Nth program (the test suite runs one in four; the
whole matrix is run by hand when the lending is changed).

--expect-unkept is for a compiler from before the change: it passes when
at least one program runs a `drop` block twice.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

KINDS = {
    # name: (k of make(), the Token owns a buffer, what the arm prints for i)
    'small_plain': (0, False, lambda i: i),
    'small_heap': (0, True, lambda i: i + 1),
    'wide_heap': (2, True, lambda i: i + i + 1),
    'big': (1, False, lambda i: i + i + 2),
    'dot': (3, False, lambda i: i),
}
ACTS = ['none', 'other', 'leave', 'replace', 'inplace', 'grow']
CHANGES = ('replace', 'inplace', 'grow')


def prelude(heap):
    return '''var made: Int = 0
nocopy object Token {
    var n: Int
    var id: Int
''' + ('    var xs: [String]\n' if heap else '') + '''    init(n: Int) {
        made = made + 1
        self.n = n
        self.id = made
''' + ('        self.xs = ["a string of token {n} that is long enough for the heap"]\n' if heap else '') + '''    }
    readonly func read() -> Int { return self.n''' + (' + self.xs.len()' if heap else '') + ''' }
    drop { println("drop {self.id}") }
}
interface Shape {
    readonly func area() -> Int
}
object Small impl Shape {
    var tok: Token
    init(i: Int) { self.tok = Token(i) }
    readonly func area() -> Int { return self.tok.read() }
}
object Big impl Shape {
    var xs: [Int]
    var name: String
    init(i: Int) {
        self.xs = [i, i + 1, i + 2]
        self.name = "big {i} with a name that is long enough for the heap"
    }
    readonly func area() -> Int { return self.xs[0] + self.xs.len() }
}
object Wide impl Shape {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var tok: Token
    init(i: Int) {
        self.a = i
        self.b = i
        self.c = i
        self.d = i
        self.e = i
        self.f = i
        self.tok = Token(i)
    }
    readonly func area() -> Int { return self.a + self.tok.read() }
}
object Dot impl Shape {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func area() -> Int { return self.n }
}
func make(k: Int, i: Int) -> Shape {
    if k == 0 { return Small(i) }
    if k == 1 { return Big(i) }
    if k == 2 { return Wide(i) }
    return Dot(i)
}
object Holder {
    var sh: Shape
    init(k: Int, i: Int) { self.sh = make(k, i) }
    func swap(k: Int, i: Int) { self.sh = make(k, i) }
}
object Outer {
    var h: Holder
    init(k: Int, i: Int) { self.h = Holder(k, i) }
}
enum Slot { Empty, Full(Holder) }
interface Wrapper {
    readonly func rank() -> Int
}
object WS impl Wrapper {
    var s: Slot
    init(k: Int, i: Int) { self.s = Slot.Full(Holder(k, i)) }
    readonly func rank() -> Int { return 1 }
}
object WW impl Wrapper {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var s: Slot
    init(k: Int, i: Int) {
        self.a = i
        self.b = i
        self.c = i
        self.d = i
        self.e = i
        self.f = i
        self.s = Slot.Full(Holder(k, i))
    }
    readonly func rank() -> Int { return 2 }
}
object Nil impl Wrapper {
    readonly func rank() -> Int { return 0 }
}
var gx: Holder = Holder(3, 0)
func other() { gx = Holder(3, 97) }
func ix(i: Int) -> Int { return i }
'''


def arms(act_stmt, leave):
    """The arms of the type match: `act_stmt` runs first, the arm prints
    what it matched, and then runs `leave` (a `return`, or nothing)."""
    a = ('\n            ' + act_stmt) if act_stmt else ''
    r = ('\n            ' + leave) if leave else ''
    return ('''{
        Small(sm) -> {''' + a + '''
            println("read {sm.tok.read()}")''' + r + '''
        }
        Big(b) -> {''' + a + '''
            println("read {b.xs[0] + b.xs[2]}")''' + r + '''
        }
        Wide(w) -> {''' + a + '''
            println("read {w.a + w.tok.read()}")''' + r + '''
        }
        Dot(d) -> {''' + a + '''
            println("read {d.n}")''' + r + '''
        }
    }''')


def enum_match(subject, inner):
    return ('match ' + subject + ''' {
        Slot.Full(h) -> {
            match h.sh ''' + inner + '''
        }
        Slot.Empty -> { }
    }''')


# Each reach: decls (globals and functions; `{A}` is the arms of the type
# match), setup (statements of main that make the value, `{K}` its kind),
# go (the body of `func go()`, which reaches the match), acts (the
# statement of an arm for each act that makes sense), after (statements of
# main that change the place once the match is over, and empty it).
G_HOLDER = dict(
    setup='gh = Holder({K}, 7)',
    acts={'replace': 'replace()', 'inplace': 'inplace()'},
    after='replace()\n    inplace()\n    gh = Holder(3, 0)',
    owner='''var gh: Holder = Holder(3, 0)
func replace() { gh = Holder(3, 99) }
func inplace() { gh.swap(3, 98) }
''')
G_LIST = dict(
    more=['read 8'],        # the stage goes on to the second element
    setup='gl.push(Holder({K}, 7))\n    gl.push(Holder(3, 8))',
    acts={'replace': 'replace()', 'inplace': 'inplace()', 'grow': 'grow()'},
    after='replace()\n    inplace()\n    grow()\n    gl.clear()',
    owner='''var gl: [Holder] = []
func replace() { gl[0] = Holder(3, 99) }
func inplace() { gl[0].swap(3, 98) }
func grow() {
    for n in range(40) { gl.push(Holder(3, 100 + n)) }
}
''')
G_SLOTS = dict(
    setup='gss.push(Slot.Full(Holder({K}, 7)))\n    gss.push(Slot.Empty)',
    acts={'replace': 'replace()', 'grow': 'grow()'},
    after='replace()\n    grow()\n    gss.clear()',
    owner='''var gss: [Slot] = []
func replace() { gss[0] = Slot.Empty }
func grow() {
    for n in range(40) { gss.push(Slot.Full(Holder(3, 100 + n))) }
}
''')

G_WRAP = dict(
    setup='gw = WS({K}, 7)',
    acts={'replace': 'replace()'},
    after='replace()',
    owner='var gw: Wrapper = Nil()\nfunc replace() { gw = Nil() }\n')
WRAP_MATCH = ('match o {\n        WS(ws) -> {\n            ' + enum_match('ws.s', '{A}')
              + '\n        }\n        WW(ww) -> { }\n        Nil(n) -> { }\n    }')
G_RES = dict(
    setup='gr.swap({K}, 7)',
    acts={'inplace': 'inplace()'},
    after='inplace()\n    gr.swap(3, 0)',
    owner='nocopy object Res {\n    var sh: Shape\n    var id: Int\n'
          '    init(k: Int, i: Int) {\n        self.sh = make(k, i)\n        self.id = i\n    }\n'
          '    func swap(k: Int, i: Int) { self.sh = make(k, i) }\n}\n'
          'var gr: Res = Res(3, 0)\nfunc inplace() { gr.swap(3, 98) }\n')

REACHES = {
    'param': dict(G_HOLDER, decls='func look(h: Holder) {\n    match h.sh {A}\n}\n', go='look(gh)'),
    'param_deep': dict(
        setup='go_ = Outer({K}, 7)',
        acts={'replace': 'replace()', 'inplace': 'inplace()'},
        after='replace()\n    inplace()\n    go_ = Outer(3, 0)',
        owner='''var go_: Outer = Outer(3, 0)
func replace() { go_ = Outer(3, 99) }
func inplace() { go_.h.swap(3, 98) }
''',
        decls='func look(o: Outer) {\n    match o.h.sh {A}\n}\n', go='look(go_)'),
    'param_handed_on': dict(G_HOLDER,
                            decls='func look(h: Holder) {\n    match h.sh {A}\n}\n'
                                  'func first(h: Holder) { look(h) }\n',
                            go='first(gh)'),
    'fnref': dict(G_HOLDER,
                  decls='func look(h: Holder) {\n    match h.sh {A}\n}\n'
                        'func run(f: func(Holder) -> Void) { f(gh) }\n',
                  go='run(look)'),
    'lambda_given': dict(G_HOLDER,
                         decls='func run(f: func(Holder) -> Void) { f(gh) }\n',
                         go='run(func(o: Holder) {\n    match o.sh {A}\n    })'),
    'lambda_local': dict(G_HOLDER, decls='',
                         go='val f = func(o: Holder) {\n    match o.sh {A}\n    }\n    f(gh)'),
    'lambda_stage': dict(G_LIST, decls='',
                         go='gl.forEach(func(o: Holder) {\n    match o.sh {A}\n    })'),
    'lambda_stage_map': dict(G_LIST, decls='', leave='return 2',
                             go='val r = gl.map(func(o: Holder) -> Int {\n    match o.sh {A}\n'
                                '        return 1\n    })\n    println("mapped {r.len()}")'),
    'enum_param': dict(
        setup='gs = Slot.Full(Holder({K}, 7))',
        acts={'replace': 'replace()'},
        after='replace()\n    gs = Slot.Empty',
        owner='var gs: Slot = Slot.Empty\nfunc replace() { gs = Slot.Full(Holder(3, 99)) }\n',
        decls='func look(s: Slot) {\n    ' + enum_match('s', '{A}') + '\n}\n', go='look(gs)'),
    'enum_temporary': dict(
        setup='', acts={}, after='', owner='',
        decls='func mk() -> Slot { return Slot.Full(Holder({K}, 7)) }\n',
        go=enum_match('mk()', '{A}')),
    'enum_for_global': dict(G_SLOTS, decls='',
                            go='for s in gss {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_local': dict(
        setup='', owner='', after='', runs=('replace',),
        acts={'replace': 'chg(ss)', 'grow': 'ss.push(Slot.Empty)'},
        decls='func chg(var ss: [Slot]) { ss[0] = Slot.Empty }\n',
        go='var ss: [Slot] = []\n    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n'
           '    for s in ss {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_local_named': dict(
        setup='', owner='', after='',
        acts={'replace': 'ss[0] = Slot.Empty'},
        decls='',
        go='var ss: [Slot] = []\n    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n'
           '    for s in ss {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_part': dict(
        setup='', owner='', after='', runs=('replace',),
        acts={'replace': 'wipe(cs)'},
        decls='object Cell {\n    var s: Slot\n    init(k: Int, i: Int) { self.s = Slot.Full(Holder(k, i)) }\n}\n'
              'func wipe(var cs: [Cell]) { cs[0].s = Slot.Empty }\n',
        go='var cs: [Cell] = []\n    cs.push(Cell({K}, 7))\n'
           '    for c in cs {\n    ' + enum_match('c.s', '{A}') + '\n    }'),
    'enum_for_narrowed': dict(
        setup='', owner='', after='', acts={},
        decls='object Bag {\n    var l: [Slot]\n    init(k: Int, i: Int) { self.l = [Slot.Full(Holder(k, i)), Slot.Empty] }\n}\n',
        go='val ob: Bag? = Bag({K}, 7)\n    if ob != null {\n        for s in ob.l {\n    '
           + enum_match('s', '{A}') + '\n        }\n    }'),
    'enum_for_val': dict(
        setup='', owner='', after='', acts={},
        decls='func mks() -> [Slot] {\n    var ss: [Slot] = []\n'
              '    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n    return ss.take()\n}\n',
        go='val ss = mks()\n    for s in ss {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_temporary': dict(
        setup='', owner='', after='', acts={},
        decls='func mks() -> [Slot] {\n    var ss: [Slot] = []\n'
              '    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n    return ss.take()\n}\n',
        go='for s in mks() {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_fixed': dict(
        setup='gfa = [Slot.Full(Holder({K}, 7)), Slot.Empty]',
        acts={'replace': 'replace()'},
        after='replace()',
        owner='var gfa: [Slot; 2] = [Slot.Empty, Slot.Empty]\nfunc replace() { gfa[0] = Slot.Empty }\n',
        decls='', go='for s in gfa {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_index_local': dict(
        setup='', owner='', after='',
        acts={'replace': 'ss[0] = Slot.Empty', 'grow': 'ss.push(Slot.Empty)'},
        decls='',
        go='var ss: [Slot] = []\n    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n    '
           + enum_match('ss[ix(0)]', '{A}') + '\n    ss[0] = Slot.Empty\n    ss.clear()'),
    'enum_index_global': dict(G_SLOTS, decls='', go=enum_match('gss[ix(0)]', '{A}')),
    'enum_index_handle': dict(
        setup='', owner='', after='', runs=('replace', 'inplace'),
        acts={'replace': 'al[0].b = Holder(3, 99)', 'inplace': 'al[0].b.swap(3, 98)'},
        decls='object Top {\n    var b: Holder\n    init(k: Int, i: Int) { self.b = Holder(k, i) }\n}\n'
              'enum Kept { Full(shared Top), Empty }\n',
        go='var ts: [Kept] = []\n    var al: [shared Top] = []\n'
           '    val t: shared Top = shared Top({K}, 7)\n    al.push(t)\n    ts.push(Kept.Full(t))\n'
           '    match ts[ix(0)] {\n        Kept.Full(h) -> {\n            match h.b.sh {A}\n        }\n'
           '        Kept.Empty -> { }\n    }'),
    'enum_type_view': dict(
        setup='', owner='', after='', acts={'replace': 'o = Nil()'}, decls='',
        go='var o: Wrapper = WS({K}, 7)\n    match o {\n        WS(ws) -> {\n            '
           + enum_match('ws.s', '{A}') + '\n        }\n        WW(ww) -> { }\n        Nil(n) -> { }\n    }\n'
           '    println("rank {o.rank()}")'),
    'enum_type_view_cell': dict(
        setup='', owner='', after='', acts={'replace': 'o = Nil()'}, decls='',
        go='var o: Wrapper = WW({K}, 7)\n    match o {\n        WS(ws) -> { }\n        WW(ww) -> {\n            '
           + enum_match('ww.s', '{A}') + '\n        }\n        Nil(n) -> { }\n    }\n'
           '    println("rank {o.rank()}")'),
    # A parameter of a lambda that is not an object given by value: an
    # interface value, a list, a `nocopy` object. What runs the lambda keeps
    # the argument as the caller of a named function does.
    'lambda_iface': dict(G_WRAP, decls='',
                         go='val f = func(o: Wrapper) {\n    ' + WRAP_MATCH + '\n    }\n    f(gw)'),
    'lambda_iface_given': dict(G_WRAP, decls='func run(f: func(Wrapper) -> Void) { f(gw) }\n',
                               go='run(func(o: Wrapper) {\n    ' + WRAP_MATCH + '\n    })'),
    'fnref_iface': dict(G_WRAP, decls='func look(o: Wrapper) {\n    ' + WRAP_MATCH + '\n}\n'
                                      'func run(f: func(Wrapper) -> Void) { f(gw) }\n',
                        go='run(look)'),
    'lambda_iface_stage': dict(
        setup='gws.push(WS({K}, 7))\n    gws.push(Nil())',
        acts={'replace': 'replace()', 'grow': 'grow()'},
        after='replace()\n    grow()\n    gws.clear()',
        owner='var gws: [Wrapper] = []\nfunc replace() { gws[0] = Nil() }\n'
              'func grow() {\n    for n in range(40) { gws.push(Nil()) }\n}\n',
        decls='', go='gws.forEach(func(o: Wrapper) {\n    ' + WRAP_MATCH + '\n    })'),
    'lambda_list': dict(G_SLOTS, decls='',
                        go='val f = func(xs: [Slot]) {\n    ' + enum_match('xs[ix(0)]', '{A}')
                           + '\n    }\n    f(gss)'),
    'lambda_list_for': dict(G_SLOTS, decls='',
                            go='val f = func(xs: [Slot]) {\n    for s in xs {\n    ' + enum_match('s', '{A}')
                               + '\n    }\n    }\n    f(gss)'),
    'lambda_list_given': dict(G_SLOTS, decls='func run(f: func([Slot]) -> Void) { f(gss) }\n',
                              go='run(func(xs: [Slot]) {\n    ' + enum_match('xs[ix(0)]', '{A}') + '\n    })'),
    'lambda_list_holders': dict(G_LIST, more=[], decls='',
                                go='val f = func(xs: [Holder]) {\n    match xs[0].sh {A}\n    }\n    f(gl)'),
    'param_nocopy': dict(G_RES, decls='func look(r: Res) {\n    match r.sh {A}\n}\n', go='look(gr)'),
    'lambda_nocopy': dict(G_RES, decls='',
                          go='val f = func(r: Res) {\n    match r.sh {A}\n    }\n    f(gr)'),
    'lambda_nocopy_given': dict(G_RES, decls='func run(f: func(Res) -> Void) { f(gr) }\n',
                                go='run(func(r: Res) {\n    match r.sh {A}\n    })'),
    # A loop over a list or an array that is a part of a temporary or lies
    # behind a temporary handle: the loop keeps the temporary.
    'enum_for_shared_call': dict(
        setup='gsl[0] = Slot.Full(Holder({K}, 7))',
        acts={'replace': 'replace()', 'grow': 'grow()'},
        after='replace()\n    grow()\n    gsl.clear()',
        owner='var gsl: shared [Slot] = shared [Slot.Empty, Slot.Empty]\n'
              'func get() -> shared [Slot] { return gsl }\n'
              'func replace() { gsl[0] = Slot.Empty }\n'
              'func grow() {\n    for n in range(40) { gsl.push(Slot.Full(Holder(3, 100 + n))) }\n}\n',
        decls='', go='for s in get() {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'for_shared_call_holders': dict(
        more=['read 8'],
        setup='ghl[0] = Holder({K}, 7)',
        acts={'replace': 'replace()', 'inplace': 'inplace()'},
        after='replace()\n    inplace()\n    ghl.clear()',
        owner='var ghl: shared [Holder] = shared [Holder(3, 0), Holder(3, 8)]\n'
              'func get() -> shared [Holder] { return ghl }\n'
              'func replace() { ghl[0] = Holder(3, 99) }\n'
              'func inplace() { ghl[0].swap(3, 98) }\n',
        decls='', go='for h in get() {\n    match h.sh {A}\n    }'),
    'enum_for_temp_handle_part': dict(
        setup='', owner='', after='', acts={},
        decls='object Bag {\n    var l: [Slot]\n    init(k: Int, i: Int) { self.l = [Slot.Full(Holder(k, i)), Slot.Empty] }\n}\n'
              'func mkb() -> shared Bag { return shared Bag({K}, 7) }\n',
        go='for s in mkb().l {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'enum_for_temp_grid': dict(
        setup='', owner='', after='', acts={},
        decls='func grid() -> [[Slot]] {\n    var g: [[Slot]] = []\n'
              '    g.push([Slot.Full(Holder({K}, 7)), Slot.Empty])\n    return g.take()\n}\n',
        go='for s in grid()[0] {\n    ' + enum_match('s', '{A}') + '\n    }'),
    'for_temp_fixed': dict(
        more=['read 8'], setup='', owner='', after='', acts={},
        decls='object Shelf {\n    var xs: [Holder; 2]\n'
              '    init(k: Int, i: Int) { self.xs = [Holder(k, i), Holder(3, 8)] }\n}\n'
              'func mkshelf() -> Shelf { return Shelf({K}, 7) }\n',
        go='for h in mkshelf().xs {\n    match h.sh {A}\n    }'),
    # The same matches in a `defer` block of the round.
    'enum_for_global_defer': dict(G_SLOTS, decls='', noleave=True,
                                  go='for s in gss {\n    defer {\n    ' + enum_match('s', '{A}')
                                     + '\n    }\n    println("round")\n    }'),
    'enum_for_local_defer': dict(
        setup='', owner='', after='', runs=('replace',), noleave=True,
        acts={'replace': 'chg(ss)'},
        decls='func chg(var ss: [Slot]) { ss[0] = Slot.Empty }\n',
        go='var ss: [Slot] = []\n    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n'
           '    for s in ss {\n    defer {\n    ' + enum_match('s', '{A}') + '\n    }\n    println("round")\n    }'),
    'enum_for_temporary_defer': dict(
        setup='', owner='', after='', acts={}, noleave=True,
        decls='func mks() -> [Slot] {\n    var ss: [Slot] = []\n'
              '    ss.push(Slot.Full(Holder({K}, 7)))\n    ss.push(Slot.Empty)\n    return ss.take()\n}\n',
        go='for s in mks() {\n    defer {\n    ' + enum_match('s', '{A}') + '\n    }\n    println("round")\n    }'),
    'for_local_holders': dict(
        setup='', owner='', after='', runs=('replace', 'inplace'),
        acts={'replace': 'chg(hs)', 'inplace': 'swp(hs)'},
        decls='func chg(var hs: [Holder]) { hs[0] = Holder(3, 99) }\n'
              'func swp(var hs: [Holder]) { hs[0].swap(3, 98) }\n',
        go='var hs: [Holder] = []\n    hs.push(Holder({K}, 7))\n'
           '    for h in hs {\n    match h.sh {A}\n    }\n    chg(hs)'),
    'for_local_holders_defer': dict(
        setup='', owner='', after='', runs=('replace', 'inplace'), noleave=True,
        acts={'replace': 'chg(hs)', 'inplace': 'swp(hs)'},
        decls='func chg(var hs: [Holder]) { hs[0] = Holder(3, 99) }\n'
              'func swp(var hs: [Holder]) { hs[0].swap(3, 98) }\n',
        go='var hs: [Holder] = []\n    hs.push(Holder({K}, 7))\n'
           '    for h in hs {\n    defer {\n    match h.sh {A}\n    }\n    println("round")\n    }\n    chg(hs)'),
    'for_holders_defer': dict(G_LIST, decls='', noleave=True,
                              go='for h in gl {\n    defer {\n    match h.sh {A}\n    }\n    println("round")\n    }'),
}


def programs():
    out = []
    for rname, r in REACHES.items():
        for kname, (k, heap, _) in KINDS.items():
            for act in ACTS:
                if act in CHANGES and act not in r['acts']:
                    continue
                if act == 'leave' and r.get('noleave'):
                    continue        # a `defer` block cannot be left with `return`
                stmt = 'other()' if act == 'other' else r['acts'].get(act, '')
                a = arms(stmt, r.get('leave', 'return') if act == 'leave' else '')
                src = prelude(heap) + r['owner'] + r['decls'].replace('{A}', a).replace('{K}', str(k))
                src += 'func go() {\n    ' + r['go'].replace('{A}', a).replace('{K}', str(k)) + '\n}\n'
                src += 'func main() {\n'
                if r['setup']:
                    src += '    ' + r['setup'].replace('{K}', str(k)) + '\n'
                src += '    go()\n    println("after")\n'
                if r['after']:
                    src += '    ' + r['after'] + '\n'
                src += '    gx = Holder(3, 0)\n    println("made {made}")\n}\n'
                more = [] if act == 'leave' and r.get('leave') is None and 'forEach' not in r['go'] \
                    else r.get('more', [])
                out.append(('%s-%s-%s' % (rname, kname, act), src, kname, act, more,
                            act in r.get('runs', ())))
    return out


def run_one(ironc, work, name, src, kname, act, more, runs):
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, 'p.iron')
    with open(path, 'w') as f:
        f.write(src)
    try:
        chk = subprocess.run([ironc, 'check', '--borrow-check=off', path], capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return name, 'fail', 'check timed out'
    if chk.returncode != 0:
        codes = sorted(set(re.findall(r'E\d{4}', chk.stdout + chk.stderr)))
        if act in CHANGES and codes in (['E0377'], ['E0346']):
            return name, 'rejected', codes[0]
        return name, 'fail', 'rejected: ' + (chk.stdout + chk.stderr)[:400]
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', 'p.bin'], cwd=d, capture_output=True, text=True,
                           timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'fail', 'build timed out'
    if b.returncode != 0:
        return name, 'fail', 'does not build: ' + (b.stdout + b.stderr)[-600:]
    try:
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', os.path.join(d, 'p.bin')],
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'fail', 'run timed out'
    lines = r.stdout.splitlines()
    drops = [x for x in lines if x.startswith('drop ')]
    if len(drops) != len(set(drops)):
        return name, 'twice', 'a drop block ran twice'
    if re.search(r'Invalid (read|write|free)|uninitialised|definitely lost', r.stderr) or r.returncode == 77:
        return name, 'fail', 'memory error: ' + r.stderr[:600]
    stop = re.search(r'^iron: .*$', r.stderr, re.M)
    if r.returncode != 0:
        if stop and act in CHANGES and not runs and 'read ' not in r.stdout:
            return name, 'stopped', stop.group(0)
        return name, 'fail', 'exit %d: %s%s' % (r.returncode, r.stdout[-200:], r.stderr[:400])
    want = 'read %d' % KINDS[kname][2](7)
    reads = [x for x in lines if x.startswith('read ')]
    if reads != [want] + more:
        return name, 'fail', 'printed %r, expected %r' % (reads, [want] + more)
    made = [x for x in lines if x.startswith('made ')]
    if len(made) != 1 or int(made[0].split()[1]) != len(drops):
        return name, 'fail', 'made %r, dropped %d' % (made, len(drops))
    return name, 'ran', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--expect-unkept', action='store_true')
    args = ap.parse_args()
    progs = programs()
    if args.only:
        progs = [p for p in progs if args.only in p[0]]
    progs = progs[::max(1, args.stride)]
    if args.list:
        for p in progs:
            print(p[0])
        return 0
    if shutil.which('valgrind') is None:
        print('type_match_lent_matrix SKIPPED (no valgrind)')
        return 0
    args.ironc = os.path.abspath(args.ironc)
    args.work = os.path.abspath(args.work)
    os.makedirs(args.work, exist_ok=True)
    with ThreadPoolExecutor(max_workers=args.j) as ex:
        results = list(ex.map(lambda p: run_one(args.ironc, args.work, *p), progs))
    count = {}
    for name, verdict, detail in results:
        count[verdict] = count.get(verdict, 0) + 1
        if verdict in ('fail', 'twice') and not (args.expect_unkept and verdict == 'twice'):
            print('FAIL %s: %s' % (name, detail))
        elif verdict in ('stopped', 'rejected'):
            print('%s %s: %s' % (verdict, name, detail))
    summary = ', '.join('%d %s' % (count[k], k) for k in sorted(count))
    if args.expect_unkept:
        if count.get('twice', 0) == 0 or count.get('fail', 0):
            print('type_match_lent_matrix FAILED (%s; a compiler from before the change runs a drop '
                  'block twice and fails in no other way)' % summary)
            return 1
        print('type_match_lent_matrix OK (before the change: %s)' % summary)
        return 0
    if count.get('fail', 0) or count.get('twice', 0):
        print('type_match_lent_matrix FAILED (%s)' % summary)
        return 1
    print('type_match_lent_matrix OK (%d programs: %s)' % (len(results), summary))
    return 0


if __name__ == '__main__':
    sys.exit(main())
