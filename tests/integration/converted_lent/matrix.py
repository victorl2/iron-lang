#!/usr/bin/env python3
"""An object of a concrete type given to a parameter of interface type is
converted where the call is written, and the conversion copies its bytes
into the interface value (#2572). The callee reads that copy, so a change
made to the object where it is kept while the call runs must stop the
program when the object is one there is one of (declared `nocopy`, or
holding such an object: #2391, #2420) or shares a list, a map, a set or a
`Box` with the copy (#2384), as it does for a variable of the interface
type. This matrix is the kinds of object by the places it is read from, the
ways the call converts it, the ways the change is reached and the changes.
One program per cell, built without the checker and run under valgrind.

    matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--stride N] [--part K/N]
              [--list]

A cell marked `stop` must stop the program (exit 134 with one of the
panics below, nothing read after a free). A cell marked `run` must end
normally with the callee having read the value as it was at the call
(`ok`), and valgrind must be clean. A cell marked `gap` is held to what it
does today by the open issue named in its name, so that it fails when the
gap is closed: `gap_<what>_issue_<n>`.

    kind    what the object is: declared `nocopy` (small, large, owning a
            String), holding a `nocopy` object (also one that owns a
            String), owning a list, a map, a set, a `Box`, an object held
            by value that owns a list; and plain numbers, or a String
            beside them, which are copied whole
    place   where it is kept: a local, a global, a field of a local or of
            a global, an element of a list or of an array of fixed size,
            a field of the receiver, a parameter handed on (by value and
            `var`), the variable of a `for` loop. (An optional object is
            given to such a parameter only once it is narrowed, which only
            a local that nothing else can reach is.)
    way     how the call converts it: a function, a parameter of optional
            interface type, a method, a function value, a method of an
            interface (through its dispatcher), an init
    route   how the change is reached while the call runs: a function
            value the call is given, a function the callee calls by name,
            a later argument of the same call
    change  a method that changes the object, a field assigned by name,
            what a list, a map, a set or a `Box` of it holds written by
            the names of the fields, a method of the part, a plain field beside the part, the whole
            object replaced, another object changed (nothing)
"""
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STOPS = ('an object that is in use was changed',
         'a value that is in use was changed',
         'a part of a value that is in use was released',
         'list changed while',
         'of an element that is in use')

PAD = ''.join(f'    var p{i}: Int\n' for i in range(12))
PAD_INIT = ''.join(f'        self.p{i} = 0\n' for i in range(12))

HEAD = '''interface Link {
    readonly func state() -> Int
    func change()
}
object Dot impl Link {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func state() -> Int { return self.n }
    func change() { self.n += 1 }
}
nocopy object Conn {
    var v: Int
    init(n: Int) { self.v = n }
    func setv(i: Int) { self.v = i }
}
nocopy object NamedConn {
    var name: String
    var v: Int
    init(n: Int) {
        self.name = "connection number {n} long enough for the heap"
        self.v = n
    }
    func setv(i: Int) {
        self.name = "closed {self.name} at {i}"
        self.v = i
    }
}
object Part {
    var k: Int
    var xs: [Int]
    init(n: Int) {
        self.k = n
        self.xs = [n, n + 1]
    }
    func set() {
        self.k += 100
        self.xs[0] = 70
    }
}
'''

# kind -> (declaration of `T`, the changes that apply). `state()` reads
# every part a change touches, so a callee that read a mix of the value as
# it was and as it is now answers a number that is neither.
KINDS = {
    'nocopy': ('''nocopy object T impl Link {
    var v: Int
    init(n: Int) { self.v = n }
    readonly func state() -> Int { return self.v }
    func change() { self.v += 100 }
}
''', 'single'),
    # (a member without bytes: in columns it lies in no recorded bytes)
    'nocopy_empty_member': ('''object Empty {
    init() { }
}
nocopy object T impl Link {
    var v: Int
    var e: Empty
    init(n: Int) {
        self.v = n
        self.e = Empty()
    }
    readonly func state() -> Int { return self.v }
    func change() { self.v += 100 }
}
''', 'single'),
    'nocopy_large': ('''nocopy object T impl Link {
    var v: Int
%s    init(n: Int) {
        self.v = n
%s    }
    readonly func state() -> Int { return self.v }
    func change() { self.v += 100 }
}
''' % (PAD, PAD_INIT), 'single'),
    'nocopy_string': ('''nocopy object T impl Link {
    var name: String
    var v: Int
    init(n: Int) {
        self.name = "connection number {n} long enough for the heap"
        self.v = n
    }
    readonly func state() -> Int { return self.v + self.name.len() }
    func change() {
        self.name = "closed {self.name}"
        self.v += 100
    }
}
''', 'single'),
    'holder': ('''object T impl Link {
    var c: Conn
    var n: Int
    init(n: Int) {
        self.c = Conn(n)
        self.n = n
    }
    readonly func state() -> Int { return self.c.v + self.n }
    func change() { self.c.setv(self.c.v + 100) }
}
''', 'holder'),
    'holder_string': ('''object T impl Link {
    var c: NamedConn
    var n: Int
    init(n: Int) {
        self.c = NamedConn(n)
        self.n = n
    }
    readonly func state() -> Int { return self.c.v + self.c.name.len() + self.n }
    func change() { self.c.setv(self.c.v + 100) }
}
''', 'holder'),
    'list': ('''object T impl Link {
    var v: Int
    var xs: [Int]
    init(n: Int) {
        self.v = n
        self.xs = [n, n + 1, n + 2]
    }
    readonly func state() -> Int { return self.xs[0] + self.v }
    func change() {
        self.v += 100
        self.xs[0] = 70
    }
    func number() { self.v += 100 }
}
''', 'listed'),
    'list_large': ('''object T impl Link {
    var v: Int
    var xs: [Int]
%s    init(n: Int) {
        self.v = n
        self.xs = [n, n + 1, n + 2]
%s    }
    readonly func state() -> Int { return self.xs[0] + self.v }
    func change() {
        self.v += 100
        self.xs[0] = 70
    }
    func number() { self.v += 100 }
}
''' % (PAD, PAD_INIT), 'listed'),
    'map': ('''object T impl Link {
    var v: Int
    var m: Map[Int, Int]
    init(n: Int) {
        self.v = n
        self.m = Map[Int, Int]()
        self.m.put(0, n)
    }
    readonly func state() -> Int { return self.m.get_or(0, 0) + self.v }
    func change() {
        self.v += 100
        self.m.put(0, 70)
    }
    func number() { self.v += 100 }
}
''', 'listed'),
    'set': ('''object T impl Link {
    var v: Int
    var s: Set[Int]
    init(n: Int) {
        self.v = n
        self.s = Set[Int]()
        self.s.add(n)
    }
    readonly func state() -> Int { return self.s.len() * 1000 + self.v }
    func change() {
        self.v += 100
        self.s.add(70)
    }
    func number() { self.v += 100 }
}
''', 'listed'),
    'box': ('''object T impl Link {
    var v: Int
    var b: Box[Part]
    init(n: Int) {
        self.v = n
        self.b = Box[Part](Part(n))
    }
    readonly func state() -> Int { return self.b.unwrap().xs[0] + self.v }
    func change() {
        self.v += 100
        self.b.unwrap().xs[0] = 70
    }
    func number() { self.v += 100 }
}
''', 'listed'),
    'part': ('''object T impl Link {
    var v: Int
    var part: Part
    init(n: Int) {
        self.v = n
        self.part = Part(n)
    }
    readonly func state() -> Int { return self.part.xs[0] + self.part.k + self.v }
    func change() {
        self.v += 100
        self.part.set()
    }
    func number() { self.v += 100 }
}
''', 'listed'),
    'plain': ('''object T impl Link {
    var v: Int
    var w: Int
    init(n: Int) {
        self.v = n
        self.w = n * 2
    }
    readonly func state() -> Int { return self.v + self.w }
    func change() {
        self.v += 100
        self.w += 100
    }
}
''', 'copied'),
    'text': ('''object T impl Link {
    var v: Int
    var name: String
    init(n: Int) {
        self.v = n
        self.name = "value number {n} long enough for the heap"
    }
    readonly func state() -> Int { return self.v + self.name.len() }
    func change() {
        self.v += 100
        self.name = "changed {self.name}"
    }
}
''', 'copied'),
}

# family -> change -> (statement with @P@ for the object where it is kept,
# what must happen, whether the statement assigns the place whole)
CHANGES = {
    'single': {
        'method': ('@P@.change()', 'stop', False),
        'field': ('@P@.v = 7', 'stop', False),
        'replace': ('@P@ = T(9)', 'stop', True),
        'nothing': ('other.change()', 'run', False),
    },
    'holder': {
        'method': ('@P@.change()', 'stop', False),
        'part_method': ('@P@.c.setv(7)', 'stop', False),
        'part_field': ('@P@.c.v = 7', 'stop', False),
        'beside': ('@P@.n = 50', 'run', False),
        'replace': ('@P@ = T(9)', 'stop', True),
        'nothing': ('other.change()', 'run', False),
    },
    'listed': {
        'method': ('@P@.change()', 'stop', False),
        # (what the list, the map, the set or the `Box` holds, written by
        # the names of the fields: no method of the object is entered)
        'by_name': ('@N@', 'stop', False),
        'number': ('@P@.number()', 'run', False),
        'nothing': ('other.change()', 'run', False),
    },
    'copied': {
        'method': ('@P@.change()', 'run', False),
        'field': ('@P@.v = 7', 'run', False),
        'replace': ('@P@ = T(9)', 'run', True),
        'nothing': ('other.change()', 'run', False),
    },
}

# The write of `by_name`, for each kind of the family `listed`.
BY_NAME = {
    'list': '@P@.xs[0] = 70',
    'list_large': '@P@.xs[0] = 70',
    'map': '@P@.m.put(0, 70)',
    'set': '@P@.s.add(70)',
    'box': '@P@.b.unwrap().xs[0] = 70',
    'part': '@P@.part.xs[0] = 70',
}

# way -> (declarations, the call with @L@ the lent operand and @F@ the
# function value)
WAYS = {
    'function': ('''func use(l: Link, f: func() -> Void) -> Int {
    f()
    return l.state()
}
''', 'use(@L@, @F@)'),
    'optional': ('''func use(l: Link?, f: func() -> Void) -> Int {
    f()
    if l != null { return l.state() }
    return -1
}
''', 'use(@L@, @F@)'),
    'method': ('''object Hub {
    var calls: Int
    init() { self.calls = 0 }
    func use(l: Link, f: func() -> Void) -> Int {
        self.calls += 1
        f()
        return l.state()
    }
}
var hub = Hub()
''', 'hub.use(@L@, @F@)'),
    'function_value': ('''func use(l: Link, f: func() -> Void) -> Int {
    f()
    return l.state()
}
var fv: func(Link, func() -> Void) -> Int = use
''', 'fv(@L@, @F@)'),
    'dispatcher': ('''interface Sink {
    func take(l: Link, f: func() -> Void) -> Int
}
object Reader impl Sink {
    var calls: Int
    init() { self.calls = 0 }
    func take(l: Link, f: func() -> Void) -> Int {
        self.calls += 1
        f()
        return l.state()
    }
}
object Idle impl Sink {
    var calls: Int
    init() { self.calls = 0 }
    func take(l: Link, f: func() -> Void) -> Int { return 0 }
}
var idle: Sink = Idle()
var sink: Sink = Reader()
''', 'sink.take(@L@, @F@)'),
    'init': ('''object Probe {
    var got: Int
    init(l: Link, f: func() -> Void) {
        f()
        self.got = l.state()
    }
}
''', 'Probe(@L@, @F@).got'),
}

OUTER = '''object Outer {
    var t: T
    var k: Int
    init() {
        self.t = T(3)
        self.k = 0
    }
}
'''

# place -> (top-level declarations, statements of main before the call,
# the lent operand, the object where it is kept as the change names it,
# the body of main: @CALL@ is the call, or None for the plain one,
# whether the place can be assigned whole)
BAG = '''object Bag {
    var ts: @LIST@
    init() { self.ts = [] }
}
'''
PLACES = {
    'local': ('', 'var t = T(3)', 't', 't', None, True),
    'global': ('var g = T(3)\n', '', 'g', 'g', None, True),
    'field_local': (OUTER, 'var o = Outer()', 'o.t', 'o.t', None, True),
    'field_global': (OUTER + 'var go = Outer()\n', '', 'go.t', 'go.t', None, True),
    'element': ('', 'var ts: [T] = []\n    ts.push(T(3))\n    ts.push(T(4))', 'ts[0]', 'ts[0]',
                None, True),
    'element_global': ('var gts: [T] = []\n', 'gts.push(T(3))\n    gts.push(T(4))', 'gts[0]',
                       'gts[0]', None, True),
    'array': ('var arr: [T; 2] = [T(3), T(4)]\n', '', 'arr[0]', 'arr[0]', None, True),
    'receiver_field': (OUTER.replace('''        self.k = 0
    }
''', '''        self.k = 0
    }
    func go(f: func() -> Void) -> Int { return @CALLSELF@ }
''') + 'var go = Outer()\n', '', 'self.t', 'go.t', 'go.go(@F@)', True),
    'parameter': ('''var g = T(3)
func outer(t: T, f: func() -> Void) -> Int { return @CALLT@ }
''', '', 't', 'g', 'outer(g, @F@)', True),
    'var_parameter': ('''var g = T(3)
func outer(var t: T, f: func() -> Void) -> Int { return @CALLT@ }
''', '', 't', 'g', 'outer(g, @F@)', True),
    'for_variable': ('var gts: [T] = []\n', 'gts.push(T(3))\n    gts.push(T(4))', 'x', 'gts[0]',
                     '@FOR@', True),
    # The places of #2938: the object has no one address there, or the
    # operand is a handle.
    'columns': ('', 'var ts: [T, layout: soa] = []\n    ts.push(T(3))\n    ts.push(T(4))', 'ts[0]',
                'ts[0]', None, True),
    'columns_global': ('var gcs: [T, layout: soa] = []\n', 'gcs.push(T(3))\n    gcs.push(T(4))',
                       'gcs[0]', 'gcs[0]', None, True),
    'columns_field': (OUTER, 'var os: [Outer, layout: soa] = []\n    os.push(Outer())\n'
                      '    os.push(Outer())', 'os[0].t', 'os[0].t', None, True),
    # (a list in rows of a type the program also keeps in columns: the two
    # share their functions)
    'rows_beside_columns': ('var gcs: [T, layout: soa] = []\n',
                            'var ts: [T] = []\n    ts.push(T(3))\n    ts.push(T(4))', 'ts[0]',
                            'ts[0]', None, True),
    # (the element is given to a `var` parameter, which names the row, and
    # the parameter is lent on)
    'given_columns': ('''var gcs: [T, layout: soa] = []
func outer(var t: T, f: func() -> Void) -> Int { return @CALLT@ }
''', 'gcs.push(T(3))\n    gcs.push(T(4))', 't', 'gcs[0]', 'outer(gcs[0], @F@)', True),
    'given_columns_interface': ('''var gcs: [T, layout: soa] = []
func outer(var t: Link, f: func() -> Void) -> Int { return @CALLT@ }
''', 'gcs.push(T(3))\n    gcs.push(T(4))', 't', 'gcs[0]', 'outer(gcs[0], @F@)', True),
    # (the same for an object in a variable and in a list in rows: the
    # parameter of the interface type is bound to the object where it lies,
    # and the elements it owns are recorded for the call it is lent on to,
    # #3066)
    'given_interface': ('''var g = T(3)
func outer(var t: Link, f: func() -> Void) -> Int { return @CALLT@ }
''', '', 't', 'g', 'outer(g, @F@)', True),
    'given_element_interface': ('''var gts: [T] = []
func outer(var t: Link, f: func() -> Void) -> Int { return @CALLT@ }
''', 'gts.push(T(3))\n    gts.push(T(4))', 't', 'gts[0]', 'outer(gts[0], @F@)', True),
    'heap_binding': ('', 'var h = heap T(3)', 'h', 'h', None, False),
    'heap_field': (OUTER, 'var ho = heap Outer()', 'ho.t', 'ho.t', None, True),
    'bounded': ('', 'var bs: [T; <=4] = []\n    bs.push(T(3))\n    bs.push(T(4))', 'bs[0]', 'bs[0]',
                None, True),
    'unwrap_field': (OUTER, 'var b = Box[Outer](Outer())', 'b.unwrap().t', 'b.unwrap().t', None,
                     True),
    # (an element of a list in the cell: the list is reached behind the
    # pointer, and is pinned as it was read)
    'unwrap_element': (BAG.replace('@LIST@', '[T]'), 'var b = Box[Bag](Bag())\n'
                       '    b.unwrap().ts.push(T(3))\n    b.unwrap().ts.push(T(4))',
                       'b.unwrap().ts[0]', 'b.unwrap().ts[0]', None, True),
    'unwrap_columns': (BAG.replace('@LIST@', '[T, layout: soa]'), 'var b = Box[Bag](Bag())\n'
                       '    b.unwrap().ts.push(T(3))\n    b.unwrap().ts.push(T(4))',
                       'b.unwrap().ts[0]', 'b.unwrap().ts[0]', None, True),
    # (the change goes through a handle a call returns)
    'handle_call_field': (OUTER + 'var gs = shared Outer()\nfunc handle() -> shared Outer { return gs }\n',
                          '', 'gs.t', 'handle().t', None, True),
}
# What a place needs after the call (a `heap` binding and a `Box` are freed
# by the program).
AFTER = {'heap_binding': 'free h', 'heap_field': 'free ho', 'unwrap_field': 'b.free()',
         'unwrap_element': 'b.free()', 'unwrap_columns': 'b.free()'}

# A by-value parameter of an object type that owns a list is itself a copy
# of where the value is kept, which shares the list: the callee of the
# outer call read the mix whether or not it handed the parameter on (the
# first and the third way of #2876). The keep of the outer call records
# the elements of the list and the cell of the `Box`, and the write stops
# the program (IRON_LENT_WRITE_CHECK).
PARAMETER_STOPS = {
    ('list', 'parameter', 'method'),
    ('list_large', 'parameter', 'method'),
    ('box', 'parameter', 'method'),
    ('part', 'parameter', 'method'),
}
# (`by_name` stops there like everywhere else.)
# (A set in such a parameter is pinned like a map since #2862, and `add`
# stops at the pin: the cell was still held to a run, outside the programs
# the test takes with --stride 6.)


# The change made through a `var` parameter the place is given to: of the
# object's own type, from a lambda that captured such a parameter, and of
# the interface type, which is bound to the object where it lies. In
# columns the address such a parameter has only names the row (#2938).
VIAS = {
    'own': 'func turn(var t: T) { @CHANGE@ }\n',
    'captured': '''func now(f: func() -> Void) { f() }
func turn(var t: T) { now(func() { @CHANGE@ }) }
''',
    'interface': 'func turn(var t: Link) { @CHANGE@ }\n',
}
VIA_PLACES = ('global', 'element_global', 'array', 'columns', 'rows_beside_columns', 'heap_binding',
              'bounded')


GIVEN_INTERFACE = ('given_interface', 'given_element_interface', 'given_columns_interface')


def program(kind, place, way, change, named=False, via=None):
    decl, family = KINDS[kind]
    text, want, whole = CHANGES[family][change]
    text = text.replace('@N@', BY_NAME.get(kind, ''))
    top, pre, lent, name, body, assignable = PLACES[place]
    if (kind, place, change) in PARAMETER_STOPS and way == 'function':
        want = 'stop'
    if place == 'bounded' and change == 'by_name' and kind in ('list', 'list_large', 'part'):
        return None         # (the C of a lambda that writes there does not compile: #1768)
    if (place in GIVEN_INTERFACE and change == 'replace' and
            ('string' not in kind or place == 'given_interface')):
        # an interface value that is lent, not a conversion: replaced as a
        # whole it is read as it was at the call (#2391), in rows as in
        # columns, unless a part nothing keeps is released in a list (what
        # a variable is assigned over is kept for the call)
        want = 'run'
    wdecl, call = WAYS[way]
    if whole and not assignable and not via:
        return None
    if via == 'interface' and change not in ('method', 'replace'):
        return None         # (what the interface declares)
    stmt = text.replace('@P@', name)
    if via:
        top += VIAS[via].replace('@CHANGE@', text.replace('@P@', 't'))
        stmt = f'turn({name})'
    if named:
        # a function of the program given as the function value: a lambda
        # that captures an object which owns a list may not be given to a
        # function value, a method of an interface or an init (E0328)
        top = f'func poke() {{ {stmt} }}\n' + top
        fn = 'poke'
    else:
        fn = 'func() { ' + stmt + ' }'
    inner = call.replace('@L@', lent).replace('@F@', 'f')
    top = top.replace('@CALLSELF@', inner).replace('@CALLT@', inner)
    if body is None:
        expr = call.replace('@L@', lent).replace('@F@', fn)
        stmts = f'    val got = {expr}\n'
    elif body == '@FOR@':
        expr = call.replace('@L@', lent).replace('@F@', fn)
        stmts = f'''    var got = -1
    var k = 0
    for x in gts {{
        if k == 0 {{ got = {expr} }}
        k += 1
    }}
'''
    else:
        stmts = f'    val got = {body.replace("@F@", fn)}\n'
    return (HEAD + decl + wdecl + 'var other = T(50)\n' + top + f'''func main() {{
    {pre}
    val before = T(3).state()
    var made = Dot(1)
    made.change()
{stmts}    {AFTER.get(place, '')}
    if got == before {{ println("ok") }} else {{ println("WRONG {{got}} {{before}}") }}
}}
'''), want


# The change reached by a function the callee calls by name, and by a later
# argument of the same call: the place is one a function can name.
ROUTE_PLACES = {
    'global': ('var g = T(3)\n', '', 'g'),
    'field_global': (OUTER + 'var go = Outer()\n', '', 'go.t'),
    'element_global': ('var gts: [T] = []\n', 'gts.push(T(3))\n    gts.push(T(4))', 'gts[0]'),
    'array': ('var arr: [T; 2] = [T(3), T(4)]\n', '', 'arr[0]'),
    'columns_global': ('var gcs: [T, layout: soa] = []\n', 'gcs.push(T(3))\n    gcs.push(T(4))',
                       'gcs[0]'),
}
ROUTES = {
    'by_name': ('''func poke() { @CHANGE@ }
func use(l: Link) -> Int {
    poke()
    return l.state()
}
''', 'use(@L@)'),
    'later_argument': ('''func poke() -> Int {
    @CHANGE@
    return 0
}
func use(l: Link, n: Int) -> Int { return l.state() + n }
''', 'use(@L@, poke())'),
    'later_argument_method': ('''func poke() -> Int {
    @CHANGE@
    return 0
}
object Hub {
    var calls: Int
    init() { self.calls = 0 }
    func use(l: Link, n: Int) -> Int { return l.state() + n }
}
var hub = Hub()
''', 'hub.use(@L@, poke())'),
}


def route_program(kind, place, route, change):
    decl, family = KINDS[kind]
    text, want, _ = CHANGES[family][change]
    top, pre, lent = ROUTE_PLACES[place]
    rdecl, call = ROUTES[route]
    return (HEAD + decl + top + 'var other = T(50)\n' +
            rdecl.replace('@CHANGE@', text.replace('@P@', lent)) + f'''func main() {{
    {pre}
    val before = T(3).state()
    var made = Dot(1)
    made.change()
    val got = {call.replace('@L@', lent)}
    if got == before {{ println("ok") }} else {{ println("WRONG {{got}} {{before}}") }}
}}
'''), want


# A cell of a kind, a place and a change that an open issue holds: (issue,
# what it prints).
HELD = {}
# Held by an open issue: (issue, kind, place, way, change, what it prints).
GAPS = {
}
# Closed: (kind, place, statements). Each must stop.
CLOSED = {
    # A field of an object that owns a list is assigned by name, which no
    # method is asked about (the first way of #2876): the assignment asks
    # about the elements it writes.
    'listed_assigned_by_name': ('list', 'global', '''    val got = use(g, func() {
        g.v += 100
        g.xs[0] = 70
    })
'''),
}


def gap_program(name):
    if name in CLOSED:
        kind, place, stmts = CLOSED[name]
    else:
        _, kind, place, stmts, _ = GAPS[name]
    top, pre = PLACES[place][0], PLACES[place][1]
    return (HEAD + KINDS[kind][0] + WAYS['function'][0] + top + f'''var other = T(50)
func main() {{
    {pre}
    val before = T(3).state()
    var made = Dot(1)
    made.change()
{stmts}    if got == before {{ println("ok") }} else {{ println("WRONG {{got}} {{before}}") }}
}}
''')


# Shapes found by probing the first version of the change: the handle the
# place is read through replaced, the same object given twice or by `var`
# beside, and the lent element or one beside it moved inside its list.
# shape -> (declarations, statements of main that set `got`, what must
# happen by family: `stop`, `run`, None where the cell is no program of the
# language, or the number of the open issue that holds the cell to what it
# prints today)
SHAPE_USE = WAYS['function'][0]
SHAPES = {
    'handle_replaced': (SHAPE_USE + OUTER, '''    var s = shared Outer()
    val got = use(s.t, func() { s = shared Outer() })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'handle_in_list_replaced': (SHAPE_USE + OUTER, '''    var ss: [shared Outer] = []
    ss.push(shared Outer())
    val got = use(ss[0].t, func() { ss[0] = shared Outer() })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'behind_handle_changed': (SHAPE_USE + OUTER, '''    var s = shared Outer()
    val got = use(s.t, func() { s.t.change() })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'given_twice': ('''func use(l: Link, m: Link, f: func() -> Void) -> Int {
    f()
    return l.state() + m.state() - m.state()
}
''', '''    var t = T(3)
    val got = use(t, t, func() { t.change() })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    # (an object that owns a list may not be given twice with `var`: E0328;
    # a holder in a list in columns is pinned there since #2420, and the pin
    # stops the list where others come and go: #2917; the same since #2580
    # for an object declared `nocopy` there, whose guard pins the list)
    'var_beside_first': ('''func use(var a: T, l: Link) -> Int {
    a.change()
    return l.state()
}
''', '''    var t = T(3)
    val got = use(t, t)
''', {'single': 'stop', 'holder': 'stop', 'listed': None, 'copied': 'run'}),
    'var_beside_second': ('''func use(l: Link, var a: T) -> Int {
    a.change()
    return l.state()
}
''', '''    var t = T(3)
    val got = use(t, t)
''', {'single': 'stop', 'holder': 'stop', 'listed': None, 'copied': 'run'}),
    'list_grown_then_changed': (SHAPE_USE, '''    var ts: [T] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        for i in range(40) { ts.push(T(i)) }
        ts[0].change()
    })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'list_grown_other_changed': (SHAPE_USE, '''    var ts: [T] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        for i in range(40) { ts.push(T(i)) }
        ts[1].change()
    })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'list_moved_then_changed': (SHAPE_USE, '''    var ts: [T] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        ts.insert(0, T(9))
        ts[1].change()
    })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'list_moved_old_slot_changed': (SHAPE_USE, '''    var ts: [T] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        ts.insert(0, T(9))
        ts[0].change()
    })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'bounded_old_slot_changed': (SHAPE_USE, '''    var ts: [T; <=4] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        ts.insert(0, T(9))
        ts[0].change()
    })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'bounded_changed': (SHAPE_USE, '''    var ts: [T; <=4] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() { ts[0].change() })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'columns_others_moved': (SHAPE_USE, '''    var ts: [T, layout: soa] = []
    ts.push(T(4))
    ts.push(T(3))
    val got = use(ts[1], func() {
        ts.push(T(9))
        ts.insert(0, T(9))
    })
''', {'single': 'stop', 'holder': None, 'listed': 'run', 'copied': 'run'}),
    'columns_changed': (SHAPE_USE, '''    var ts: [T, layout: soa] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() { ts[0].change() })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'heap_binding_changed': (SHAPE_USE, '''    var h = heap T(3)
    val got = use(h, func() { h.change() })
    free h
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    # The `Box` is freed, by the function value the call is given, while
    # the callee reads its copy of an object in the cell (#2938).
    'box_freed': (SHAPE_USE + OUTER, '''    var b = Box[Outer](Outer())
    val got = use(b.unwrap().t, func() { b.free() })
''', {'single': 'stop', 'holder': 'stop', 'listed': 'stop', 'copied': 'run'}),
    'box_beside_changed': (SHAPE_USE + OUTER, '''    var b = Box[Outer](Outer())
    val got = use(b.unwrap().t, func() { b.unwrap().k = 5 })
    b.free()
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'box_other_changed': (SHAPE_USE + OUTER, '''    var b = Box[Outer](Outer())
    var c = Box[Outer](Outer())
    val got = use(b.unwrap().t, func() { c.unwrap().t.change() })
    b.free()
    c.free()
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    # Nothing is left behind by a record in columns or behind a handle: the
    # object is changed, and the list grows, once the call has returned.
    'columns_changed_after': (SHAPE_USE, '''    var ts: [T, layout: soa] = []
    ts.push(T(3))
    ts.push(T(4))
    var got = 0
    for i in range(20) {
        got = use(ts[0], func() { ts[1].change() })
        ts.push(T(i))
    }
    ts[0] = T(3)
    got = use(ts[0], func() { other.change() })
    ts[0].change()
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'columns_other_changed': (SHAPE_USE, '''    var ts: [T, layout: soa] = []
    ts.push(T(3))
    ts.push(T(4))
    val got = use(ts[0], func() {
        ts[1].change()
        ts[1] = T(9)
    })
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'heap_binding_changed_after': (SHAPE_USE, '''    var h = heap T(3)
    var k = heap T(3)
    var got = 0
    for i in range(20) { got = use(h, func() { k.change() }) }
    h.change()
    free h
    free k
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
    'heap_binding_nested': (SHAPE_USE, '''    var h = heap T(3)
    val got = use(h, func() { val inner = use(h, func() { other.change() }) })
    h.change()
    free h
''', {'single': 'run', 'holder': 'run', 'listed': 'run', 'copied': 'run'}),
}
# The cells of these shapes that an open issue holds, by kind: (issue, what
# the program prints today). None today: behind a `heap` binding the
# object is recorded where the handle points, in columns it is recorded
# member by member (#2938), and an owner of a list or of a `Box` is asked
# about by the elements of the list and the cell of the `Box` (#2876).
SHAPE_HELD = {}


def shape_cells():
    for shape, (top, stmts, wants) in SHAPES.items():
        for kind in KINDS:
            want = wants[KINDS[kind][1]]
            if want is None:
                continue
            src = (HEAD + KINDS[kind][0] + 'var other = T(50)\n' + top + f'''func main() {{
    val before = T(3).state()
    var made = Dot(1)
    made.change()
{stmts}    if got == before {{ println("ok") }} else {{ println("WRONG {{got}} {{before}}") }}
}}
''')
            if isinstance(want, int):
                held = SHAPE_HELD.get((shape, kind))
                if not held:
                    continue
                yield f'gap_{shape}_{kind}_issue_{held[0]}', src, 'gap:' + held[1]
            else:
                yield f'shape_{shape}_{kind}', src, want


def cells():
    yield from shape_cells()
    for name in GAPS:
        yield f'gap_{name}_issue_{GAPS[name][0]}', gap_program(name), 'gap:' + GAPS[name][4]
    for name in CLOSED:
        yield f'closed_{name}', gap_program(name), 'stop'
    # kinds by places by changes, through a function and a function value
    # the call is given
    for kind in KINDS:
        for place in PLACES:
            for change in CHANGES[KINDS[kind][1]]:
                made = program(kind, place, 'function', change)
                held = HELD.get((kind, place, change))
                if held:
                    yield f'gap_{kind}_{place}_{change}_issue_{held[0]}', made[0], 'gap:' + held[1]
                elif made:
                    yield f'place_{kind}_{place}_{change}', made[0], made[1]
    # kinds by ways of converting, for three places
    for kind in KINDS:
        for way in WAYS:
            if way == 'function':
                continue
            for place in ('global', 'element_global', 'receiver_field', 'columns_global'):
                for change in ('method', 'nothing'):
                    made = program(kind, place, way, change, named=True)
                    if made:
                        yield f'way_{kind}_{way}_{place}_{change}', made[0], made[1]
    # kinds by places by changes, through a `var` parameter
    for kind in KINDS:
        for via in VIAS:
            for place in VIA_PLACES:
                for change in CHANGES[KINDS[kind][1]]:
                    if change == 'nothing':
                        continue
                    made = program(kind, place, 'function', change, via=via)
                    if made:
                        yield f'var_{kind}_{via}_{place}_{change}', made[0], made[1]
    # kinds by routes
    for kind in KINDS:
        for route in ROUTES:
            for place in ROUTE_PLACES:
                for change in ('method', 'nothing'):
                    src, want = route_program(kind, place, route, change)
                    yield f'route_{kind}_{route}_{place}_{change}', src, want


# The cells a run with --stride never leaves out: the shapes and the
# changes that each of the places of #2938 was open for, for the kinds
# that are or hold an object declared `nocopy`, and what a parameter of
# the interface type was open for (#3066).
ALWAYS_SHAPES = ('shape_columns_changed_', 'shape_heap_binding_changed_', 'shape_box_freed_',
                 'shape_bounded_changed_')
ALWAYS_PLACES = ('columns', 'rows_beside_columns', 'unwrap_field', 'unwrap_element',
                 'unwrap_columns', 'handle_call_field')
ALWAYS_KINDS = [k for k in KINDS if KINDS[k][1] in ('single', 'holder')]


def always(name):
    if name.startswith(ALWAYS_SHAPES):
        return True
    return (any(name == f'place_{kind}_{place}_{change}'
                for kind in ALWAYS_KINDS for place in ALWAYS_PLACES
                for change in ('field', 'replace')) or
            any(name == f'place_{kind}_{place}_{change}'
                for kind in ('list', 'box') for place in GIVEN_INTERFACE
                for change in ('method', 'by_name')) or
            any(name == f'var_{kind}_{via}_{place}_replace'
                for kind in ('nocopy_string', 'holder_string') for via in VIAS
                for place in ('global', 'columns', 'rows_beside_columns')))


def run_one(ironc, work, name, src, want):
    path = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True, text=True,
                           timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'the build timed out'
    if b.returncode != 0:
        return name, 'does not build: ' + (b.stdout + b.stderr)[-600:]
    try:
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=300, errors='replace')
    except subprocess.TimeoutExpired:
        return name, 'the run timed out'
    finally:
        if os.path.exists(exe):
            os.remove(exe)
    err = r.stderr
    if 'Invalid read' in err or 'Invalid write' in err or 'Invalid free' in err:
        return name, 'memory error: ' + err[:600]
    if want == 'stop':
        if r.returncode in (134, -6) and any(s in err for s in STOPS):
            return name, None
        return name, f'not stopped (exit {r.returncode}): {r.stdout.strip()} {err[:300]}'
    if want.startswith('gap:'):
        if r.returncode == 0 and r.stdout.strip() == want[4:]:
            return name, None
        return name, (f'the gap is closed or moved (exit {r.returncode}): {r.stdout.strip()} '
                      f'{err[:200]}')
    if r.returncode != 0:
        return name, f'stopped or failed (exit {r.returncode}): {err[:400]}'
    if r.stdout.strip() != 'ok':
        return name, f'the callee did not read the value as it was: {r.stdout.strip()}'
    return name, None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc, work = sys.argv[1], sys.argv[2]
    jobs, only, stride, listing, part = 4, None, 1, False, None
    args = sys.argv[3:]
    while args:
        a = args.pop(0)
        if a == '-j':
            jobs = int(args.pop(0))
        elif a == '--only':
            only = args.pop(0)
        elif a == '--stride':
            stride = int(args.pop(0))
        elif a == '--part':
            # one of N parts of the programs, which can run side by side
            part = [int(n) for n in args.pop(0).split('/')]
        elif a == '--list':
            listing = True
    todo = [c for c in cells() if not only or only in c[0]]
    if stride > 1:
        # every gap cell, the cells that hold the places of #2938 closed,
        # and one program in `stride` of the rest
        todo = [c for i, c in enumerate(todo)
                if c[0].startswith('gap_') or always(c[0]) or i % stride == 0]
    if part:
        todo = todo[part[0] - 1::part[1]]
    if listing:
        for name, _, want in todo:
            print(name, want)
        return 0
    if not shutil.which('valgrind'):
        print('converted_lent_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    failed = []
    with ThreadPoolExecutor(jobs) as ex:
        for name, why in ex.map(lambda c: run_one(ironc, work, *c), todo):
            if why:
                failed.append((name, why))
    for name, why in failed:
        print(f'FAIL {name}: {why}')
    if failed:
        print(f'converted_lent_matrix FAILED ({len(failed)} of {len(todo)} programs)')
        return 1
    stops = sum(1 for c in todo if c[2] == 'stop')
    gaps = sum(1 for c in todo if c[2].startswith('gap:'))
    print(f'converted_lent_matrix OK ({len(todo)} programs: {stops} stopped, '
          f'{len(todo) - stops - gaps} read the value as it was, {gaps} held by an open issue)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
