#!/usr/bin/env python3
"""A copy of a value that holds or keeps a `nocopy` part (#2612): every
kind of value by every way a second owner of it can be asked for.

A `nocopy` object has one owner, and its `drop` block runs once. A copy of
a list, a map or a set is made element by element, and a copy of an
object, a tuple, an enum or an interface value part by part, so a value
that holds a `nocopy` part by value, or keeps one in a list, a map or a
set it owns, has no copy: the copy and the original would both own the
part and drop it. `get()` of a lock guard, `copy()`, a binding, an
assignment, an insertion and every other way below must be an error
(E0286, or E0328 where the list rule answers first), without the checker,
with --borrow-check=on and with --borrow-check=strict.

  kind    holder   an object with a `nocopy` field
          desk     an object with a list of `nocopy` objects
          book     an object with a map of them
          tuple    a tuple with such a list
          opt      an optional list
          slot     an enum with such a list as a payload
          wslot    an object that holds that enum
          optslot  an optional enum
          farr     an array of fixed size of such lists
          list     the list itself
          map      the map itself
          keeper   an interface value; an implementor keeps such a list
          owner    an interface value; an implementor has a `nocopy` field
          zoo      an object with a list of the first of those interface values
  way     see WAYS: `get()` of the three lock guards, `copy()` of the
          value where it is (a binding, a field, an element, a map value,
          a loop variable, a parameter, behind a guard), the methods of a
          list and a map that copy (`copy`, `filter`, `values`, `get_or`,
          `reduce`, `fill`), and the places that take a value as their own (a
          binding, an assignment, a field, an element, a tuple, a
          channel, a lock, a `var` parameter, a `match` arm, a global, the
          names a tuple is taken apart into), and a copy written in the
          initializer of a global

RETURNS are the places a function can return such a value from without
owning it: a parameter, a global, the variable of a loop, the payload of a
match, whatever the type of the result (#2784). They are crossed with the
kinds above and with RETURN_KINDS, which hold the `nocopy` object by value.

Such a value moves instead: `take()` of a local binding (manual 6.8.1),
`return` of a local, and the payload of a `match` on a fresh value, also
as the value of `return match ...` (RETURN_MOVES). These run under
valgrind like the controls: each `drop` block runs once.

KNOWN lists the cells an open issue holds: they are accepted and drop the
part twice. A listed cell that is rejected fails the test: remove it.

The control kinds can be copied (an object with a list of strings, one
with a list of `shared` handles to the `nocopy` object, an interface
whose implementors hold plain values; a channel and a lock in a tuple that
is a field of a temporary, which are shared by their count): the explicit
copies of them must
check in the three modes, build, and run under valgrind with no error, no
leak and each `drop` block run once.

Usage: nocopy_copy_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--expect-broken] [--list]
--expect-broken: for a compiler without the fix; counts the cells that
must be rejected and are accepted, and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

MODES = (('off', ['--borrow-check=off']), ('on', ['--borrow-check=on']), ('strict', ['--borrow-check=strict']))
CODE_RE = re.compile(r'error\[(E\d+)\]')
REJECTED = {'E0286', 'E0328'}

PRELUDE = '''nocopy object Res {
    val id: Int
    val note: String
    drop { println("drop {self.id}") }
}
func mk(i: Int) -> Res { return Res(i, "resource number {i}, long enough for the heap") }
func mklist(i: Int) -> [Res] {
    var xs: [Res] = []
    xs.push(mk(i))
    return xs
}
func mkmap(i: Int) -> Map[Int, Res] {
    var m: Map[Int, Res] = Map()
    m.put(i, mk(i))
    return m
}
func mkhandles(i: Int) -> [shared Res] {
    var xs: [shared Res] = []
    xs.push(shared Res(i, "resource number {i}, long enough for the heap"))
    return xs
}
object Holder {
    val r: Res
    val n: Int
}
object Desk {
    val rs: [Res]
    val n: Int
}
object Book {
    val m: Map[Int, Res]
    val n: Int
}
enum Slot { Empty, Full([Res]) }
enum Has { Empty, One(Res) }
object WSlot {
    val s: Slot
}
interface Shape { readonly func area() -> Int }
object Keeper impl Shape {
    val rs: [Res]
    readonly func area() -> Int { return self.rs.len() }
}
object Plain impl Shape {
    val n: Int
    readonly func area() -> Int { return self.n }
}
interface Tool { readonly func size() -> Int }
object Owner impl Tool {
    val r: Res
    readonly func size() -> Int { return self.r.id }
}
object Zoo {
    val shapes: [Shape]
}
func mkshapes(i: Int) -> [Shape] {
    var ss: [Shape] = []
    ss.push(Keeper(mklist(i)))
    return ss
}
object Names {
    val names: [String]
    val n: Int
}
object Handles {
    val hs: [shared Res]
    val n: Int
}
interface Label { readonly func text() -> String }
object Tag impl Label {
    val t: String
    readonly func text() -> String { return self.t }
}
'''

# kind: (type, a fresh value of it for the number I)
KINDS = {
    'holder': ('Holder', 'Holder(mk(I), 3)'),
    'desk': ('Desk', 'Desk(mklist(I), 3)'),
    'book': ('Book', 'Book(mkmap(I), 3)'),
    'tuple': ('(Int, [Res])', '(4, mklist(I))'),
    'opt': ('[Res]?', 'mklist(I)'),
    'slot': ('Slot', 'Slot.Full(mklist(I))'),
    'wslot': ('WSlot', 'WSlot(Slot.Full(mklist(I)))'),
    'optslot': ('Slot?', 'Slot.Full(mklist(I))'),
    'farr': ('[[Res]; 1]', '[mklist(I)]'),
    'list': ('[Res]', 'mklist(I)'),
    'map': ('Map[Int, Res]', 'mkmap(I)'),
    'keeper': ('Shape', 'Keeper(mklist(I))'),
    'owner': ('Tool', 'Owner(mk(I))'),
    'zoo': ('Zoo', 'Zoo(mkshapes(I))'),
}
CONTROLS = {
    'names': ('Names', 'Names(["a name long enough for the heap, number {I}"], 3)'),
    'handles': ('Handles', 'Handles(mkhandles(I), 3)'),
    'label': ('Label', 'Tag("a tag long enough for the heap, number {I}")'),
    # counted handles: a tuple of them is taken apart by sharing each
    'channel': ('Channel[Int]', 'Channel(I + 1)'),
    'lock': ('Mutex[Int]', 'Mutex(I)'),
}
HANDLES = ('channel', 'lock')
HANDLE_WAYS = ('destructure_temporary',)

LIST = '    var xs: [T] = []\n    xs.push(mkv(1))\n'
MAP = '    var m: Map[Int, T] = Map()\n    m.put(1, mkv(1))\n'
VAL = '    val v: T = mkv(1)\n'
# way: (the body of main, the declarations it needs)
WAYS = {
    # get() of a guard
    'mutex_get': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    val g = mu.lock()\n    val y = g.get()\n', ''),
    'mutex_get_inline': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    see(mu.lock().get())\n', 'see'),
    'read_get': ('    val mu: RWLock[T] = RWLock(mkv(1))\n    val g = mu.read()\n    val y = g.get()\n', ''),
    'write_get': ('    val mu: RWLock[T] = RWLock(mkv(1))\n    val g = mu.write()\n    val y = g.get()\n', ''),
    'mutex_get_copy': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    val g = mu.lock()\n    val y = g.get().copy()\n', ''),
    'read_get_copy': ('    val mu: RWLock[T] = RWLock(mkv(1))\n    val y = mu.read().get().copy()\n', ''),
    'mutex_get_generic': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    val y = peek(mu)\n', 'peek'),
    'mutex_get_spawn': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    val t = spawn("t") {\n'
                        '        val y = mu.lock().get()\n        return 1\n    }\n    val n = await t\n', ''),
    'mutex_get_lambda': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    val f = func() -> Int {\n'
                         '        val y = mu.lock().get()\n        return 1\n    }\n    val n = f()\n', ''),
    # copy() where the value is
    'copy': (VAL + '    val w = v.copy()\n', ''),
    'field_copy': ('    val w = Wrap(mkv(1))\n    val y = w.f.copy()\n', 'Wrap'),
    'wrap_copy': ('    val w = Wrap(mkv(1))\n    val y = w.copy()\n', 'Wrap'),
    'param_copy': (VAL + '    dup(v)\n', 'dup'),
    'opt_copy': ('    val v: T? = mkv(1)\n    val y = v.copy()\n', ''),
    'tuple_copy': ('    val v: (Int, T) = (1, mkv(1))\n    val y = v.copy()\n', ''),
    'list_get_copy': (LIST + '    val y = xs.get(0).copy()\n', ''),
    'list_index_copy': (LIST + '    val y = xs[0].copy()\n', ''),
    'list_for_copy': (LIST + '    for x in xs {\n        val y = x.copy()\n    }\n', ''),
    'map_get_copy': (MAP + '    val n = m.get(1).copy()\n', ''),
    'map_for_copy': (MAP + '    for (k, x) in m {\n        val y = x.copy()\n    }\n', ''),
    # methods that copy
    'list_copy': (LIST + '    val ys = xs.copy()\n', ''),
    'list_filter': (LIST + '    val ys = xs.filter(func(x: T) -> Bool { return true })\n', ''),
    'map_copy': (MAP + '    val n = m.copy()\n', ''),
    'map_values': (MAP + '    val n = m.values()\n', ''),
    'map_get_or': (MAP + '    val n = m.get_or(1, mkv(2))\n', ''),
    'map_get_or_copy': (MAP + '    val n = m.get_or(1, mkv(2)).copy()\n', ''),
    'reduce': ('    val ns = [1, 2]\n'
               '    val y = ns.reduce(mkv(1), func(a: T, n: Int) -> T { return mkv(n + 5) })\n', ''),
    # places that take a value as their own
    'bind_ident': (VAL + '    val w = v\n', ''),
    'bind_index': (LIST + '    val y = xs[0]\n', ''),
    'bind_get': (LIST + '    val y = xs.get(0)\n', ''),
    'bind_field': ('    val w = Wrap(mkv(1))\n    val y = w.f\n', 'Wrap'),
    'bind_map_get': (MAP + '    val y = m.get(1)\n', ''),
    'bind_for': (LIST + '    for x in xs {\n        val y = x\n    }\n', ''),
    'bind_optional': (VAL + '    val o: T? = v\n', ''),
    'bind_global': ('    val w = G\n', 'G'),
    'bind_match': (VAL + '    val w = match 1 {\n        1 -> v\n        else -> mkv(2)\n    }\n', ''),
    'assign': (VAL + '    var w: T = mkv(2)\n    w = v\n', ''),
    'assign_field': (VAL + '    var w = VWrap(mkv(2))\n    w.f = v\n', 'VWrap'),
    'push': (VAL + '    var xs: [T] = []\n    xs.push(v)\n', ''),
    'put': (VAL + '    var m: Map[Int, T] = Map()\n    m.put(1, v)\n', ''),
    'construct': (VAL + '    val w = Wrap(v)\n', 'Wrap'),
    'tuple_literal': (VAL + '    val t = (1, v)\n', ''),
    'array_literal': (VAL + '    val t = [v]\n', ''),
    'send': (VAL + '    val ch: Channel[T] = Channel(2)\n    ch.send(v)\n', ''),
    'mutex_new': (VAL + '    val mu: Mutex[T] = Mutex(v)\n', ''),
    'guard_set': (VAL + '    val mu: Mutex[T] = Mutex(mkv(2))\n    mu.lock().set(v)\n', ''),
    'var_param': ('    var v: T = mkv(1)\n    swap(v)\n', 'swap'),
    'return_field': ('    val w = Wrap(mkv(1))\n    val y = out_field(w)\n', 'Wrap out_field'),
    'return_index': (LIST + '    val y = out_index(xs)\n', 'out_index'),
    'shared': (VAL + '    val h = shared v\n', ''),
    'heap': (VAL + '    val h = heap v\n    free h\n', ''),
    'heap_field': ('    val w = Wrap(mkv(1))\n    val h = heap w.f\n    free h\n', 'Wrap'),
    'heap_index': (LIST + '    val h = heap xs[0]\n    free h\n', ''),
    'destructure': ('    val t = (1, mkv(1))\n    val (a, b) = t\n', ''),
    'destructure_field': ('    val w = TWrap((1, mkv(1)))\n    val (a, b) = w.t\n', 'TWrap'),
    'destructure_temporary': ('    val (a, b) = mkt(1).t\n', 'TWrap mkt'),
    'fill': ('    val ys = fill(2, mkv(1))\n', ''),
    'fill_binding': (VAL + '    val ys = fill(2, v)\n', ''),
    # the same in the initializer of a global, and in a lambda written there
    'global_copy': ('    println("{N}")\n', 'G N_copy'),
    'global_mutex_get': ('    println("{N}")\n', 'MU N_get'),
    'global_lambda_copy': ('    val v: T = mkv(1)\n    println("{SITE(v)}")\n', 'SITE_copy'),
    'global_lambda_mutex_get': ('    val mu: Mutex[T] = Mutex(mkv(1))\n    println("{SITE(mu)}")\n', 'SITE_get'),
}
DECLS = {
    'Wrap': 'object Wrap {\n    val f: T\n}\n',
    'VWrap': 'object VWrap {\n    var f: T\n    init(f: T) { self.f = f }\n}\n',
    'see': 'func see(v: T) { println("see") }\n',
    'peek': 'func peek[X](m: Mutex[X]) -> Int {\n    val y = m.lock().get()\n    return 1\n}\n',
    'dup': 'func dup(v: T) {\n    val c = v.copy()\n    println("dup")\n}\n',
    'swap': 'func swap(var v: T) {\n    val old = v\n    v = mkv(3)\n}\n',
    'out_field': 'func out_field(w: Wrap) -> T { return w.f }\n',
    'out_index': 'func out_index(xs: [T]) -> T { return xs[0] }\n',
    'G': 'val G: T = mkv(7)\n',
    'Maybe': 'enum Maybe { None, Some(T) }\nfunc pick(i: Int) -> Maybe { return Maybe.Some(mkv(i)) }\n',
    'TWrap': 'object TWrap {\n    val t: (Int, T)\n}\n',
    'mkt': 'func mkt(i: Int) -> TWrap { return TWrap((i, mkv(i))) }\n',
    'MU': 'val MU: Mutex[T] = Mutex(mkv(7))\n',
    'N_copy': 'val H: T = G.copy()\nval N: Int = 1\n',
    'N_get': 'val H: T = MU.lock().get()\nval N: Int = 1\n',
    'SITE_copy': 'val SITE: func(T) -> Int = func(x: T) -> Int {\n'
                 '    val c = x.copy()\n    return 1\n}\n',
    'SITE_get': 'val SITE: func(Mutex[T]) -> Int = func(mu: Mutex[T]) -> Int {\n'
                '    val y = mu.lock().get()\n    return 1\n}\n',
}

# Ways that put the value in a list: there is no list of tuples (E0202).
IN_LIST = {'heap_index', 'fill', 'fill_binding', 'list_get_copy', 'list_index_copy', 'list_for_copy', 'list_copy', 'list_filter',
           'bind_index', 'bind_get', 'bind_for', 'push', 'array_literal', 'return_index', 'map_values'}


def unwritable(kind, way):
    """A cell the language has no program for, whatever the value owns."""
    if kind == 'tuple' and way in IN_LIST:
        return True                     # no list of tuples
    if kind in ('opt', 'optslot') and way in ('opt_copy', 'bind_optional', 'shared'):
        return True                     # no optional of an optional, no `shared` of one
    if kind == 'map' and way == 'opt_copy':
        return True                     # `Map[..]?` has no copy() (E0204)
    return False


# Cells an open issue holds: accepted, and the part is dropped twice.
KNOWN = {}

# More kinds, for the returns below: the `nocopy` object itself and the
# values that hold it by value, not in a list, a map or a set.
RETURN_KINDS = {
    'res': ('Res', 'mk(I)'),
    'optres': ('Res?', 'mk(I)'),
    'optholder': ('Holder?', 'Holder(mk(I), 3)'),
    'restuple': ('(Res, Int)', '(mk(I), 3)'),
    'has': ('Has', 'Has.One(mk(I))'),
    'opthas': ('Has?', 'Has.One(mk(I))'),
    'resarr': ('[Res; 1]', '[mk(I)]'),
}

# `return x` of a binding the function does not own (#2784): a parameter, a
# global, the variable of a loop, the payload of a match, in a function, a
# method, a generic function, a lambda and a spawn. The result has the type
# of the value or is an optional of it; an optional is also returned
# narrowed (N is the type a null test finds).
RETURNS = {
    'return_param': (VAL + '    val w = back(v)\n', 'func back(v: T) -> T { return v }\n'),
    'return_param_opt': (VAL + '    val w = back(v)\n', 'func back(v: T) -> T? { return v }\n'),
    'return_param_narrowed': (VAL + '    val w = back(v)\n',
                              'func back(v: T) -> N {\n    if v != null { return v }\n    return mkn(2)\n}\n'),
    'return_var_param': ('    var v: T = mkv(1)\n    val w = back(v)\n',
                         'func back(var v: T) -> T { return v }\n'),
    'return_either': (VAL + '    val u: T = mkv(2)\n    val w = back(v, u, 1)\n',
                      'func back(a: T, b: T, n: Int) -> T {\n    if n > 0 { return a }\n    return b\n}\n'),
    'return_generic': (VAL + '    val w = ident(v)\n', 'func ident[X](x: X) -> X { return x }\n'),
    'return_method': (VAL + '    var b = Back(1)\n    val w = b.back(v)\n',
                      'object Back {\n    val n: Int\n    func back(v: T) -> T { return v }\n}\n'),
    'return_global': ('    val w = get_global()\n', 'val G: T = mkv(7)\nfunc get_global() -> T { return G }\n'),
    'return_global_var': ('    val w = get_global()\n',
                          'var G: T = mkv(7)\nfunc get_global() -> T { return G }\n'),
    'return_global_opt': ('    val w = get_global()\n',
                          'val G: T = mkv(7)\nfunc get_global() -> T? { return G }\n'),
    'return_global_narrowed': ('    val w = get_global()\n',
                               'val G: T = mkv(7)\nfunc get_global() -> N {\n'
                               '    if G != null { return G }\n    return mkn(2)\n}\n'),
    'return_global_lambda': ('    val f = func() -> T { return G }\n    val w = f()\n', 'val G: T = mkv(7)\n'),
    'return_global_spawn': ('    val t = spawn("t") { return G }\n    val w = await t\n',
                            'val G: T = mkv(7)\n'),
    'return_loop': (LIST + '    val w = first(xs)\n',
                    'func first(xs: [T]) -> T {\n    for x in xs { return x }\n    return mkv(2)\n}\n'),
    'return_loop_opt': (LIST + '    val w = first(xs)\n',
                        'func first(xs: [T]) -> T? {\n    for x in xs { return x }\n    return null\n}\n'),
    'return_loop_local': ('    val w = first()\n',
                          'func first() -> T {\n' + LIST + '    for x in xs { return x }\n'
                          '    return mkv(2)\n}\n'),
    'return_loop_narrowed': (LIST + '    val w = first(xs)\n',
                             'func first(xs: [T]) -> N {\n    for x in xs {\n'
                             '        if x != null { return x }\n    }\n    return mkn(2)\n}\n'),
    'return_map_loop': (MAP + '    val w = first(m)\n',
                        'func first(m: Map[Int, T]) -> T {\n    for (k, x) in m { return x }\n'
                        '    return mkv(2)\n}\n'),
    'return_map_loop_narrowed': (MAP + '    val w = first(m)\n',
                                 'func first(m: Map[Int, T]) -> N {\n    for (k, x) in m {\n'
                                 '        if x != null { return x }\n    }\n    return mkn(2)\n}\n'),
    'return_payload': ('    val e = Maybe.Some(mkv(1))\n    val w = out(e)\n',
                       'enum Maybe { None, Some(T) }\nfunc out(e: Maybe) -> T {\n    match e {\n'
                       '        Maybe.Some(x) -> { return x }\n        Maybe.None -> { println("none") }\n'
                       '    }\n    return mkv(2)\n}\n'),
    'return_payload_opt': ('    val e = Maybe.Some(mkv(1))\n    val w = out(e)\n',
                           'enum Maybe { None, Some(T) }\nfunc out(e: Maybe) -> T? {\n    match e {\n'
                           '        Maybe.Some(x) -> { return x }\n        Maybe.None -> { println("none") }\n'
                           '    }\n    return null\n}\n'),
    'return_payload_local': ('    val w = out()\n',
                             'enum Maybe { None, Some(T) }\nfunc out() -> T {\n'
                             '    val e = Maybe.Some(mkv(1))\n    return match e {\n        Maybe.Some(x) -> x\n'
                             '        Maybe.None -> mkv(2)\n    }\n}\n'),
    'return_payload_fresh': ('    val w = out(1)\n',
                             'enum Maybe { None, Some(T) }\nfunc pick(i: Int) -> Maybe { return Maybe.Some(mkv(i)) }\n'
                             'func out(n: Int) -> T {\n    match pick(n) {\n        Maybe.Some(x) -> { return x }\n'
                             '        Maybe.None -> { println("none") }\n    }\n    return mkv(2)\n}\n'),
    'return_payload_two': ('    val w = out(1)\n',
                           'enum Pair { None, Two(T, Int) }\nfunc pick(i: Int) -> Pair { return Pair.Two(mkv(i), i) }\n'
                           'func out(n: Int) -> T {\n    return match pick(n) {\n        Pair.Two(x, k) -> x\n'
                           '        Pair.None -> mkv(2)\n    }\n}\n'),
    'return_heap': ('    val w = out(1)\n',
                    'func out(i: Int) -> T {\n    val h = heap mkv(i)\n    defer { free h }\n    return h\n}\n'),
    'return_heap_opt': ('    val w = out(1)\n',
                        'func out(i: Int) -> T? {\n    val h = heap mkv(i)\n    defer { free h }\n    return h\n}\n'),
    'return_lambda_param': (VAL + '    val f = func(x: T) -> T { return x }\n    val w = f(v)\n', ''),
    'return_lambda_map': (LIST + '    val ys = xs.map(func(x: T) -> T { return x })\n', ''),
    'return_lambda_loop': (LIST + '    val f = func(ys: [T]) -> T {\n        for y in ys { return y }\n'
                           '        return mkv(2)\n    }\n    val w = f(xs)\n', ''),
}

# The same value returned where the function owns it: it moves.
RETURN_MOVES = {
    'return_own': ('    val w = own(1)\n', 'func own(i: Int) -> T {\n    val v: T = mkv(i)\n    return v\n}\n'),
    'return_own_var': ('    val w = own(1)\n',
                       'func own(i: Int) -> T {\n    var v: T = mkv(i)\n    if i > 5 { v = mkv(i + 1) }\n    return v\n}\n'),
    'return_own_opt': ('    val w = own(1)\n', 'func own(i: Int) -> T? {\n    val v: T = mkv(i)\n    return v\n}\n'),
    'return_own_narrowed': ('    val w = own(1)\n',
                            'func own(i: Int) -> N {\n    val v: T = mkv(i)\n    if v != null { return v }\n'
                            '    return mkn(2)\n}\n'),
    'return_own_part': ('    val w = own(1)\n',
                        'func own(i: Int) -> T {\n    val (v, n) = (mkv(i), i)\n    return v\n}\n'),
    # the payload a value match gives, of a subject nothing else owns
    'return_match_fresh': ('    val w = out(1)\n    val u = out(0)\n',
                           'enum Maybe { None, Some(T) }\nfunc pick(i: Int) -> Maybe {\n'
                           '    if i > 0 { return Maybe.Some(mkv(i)) }\n    return Maybe.None\n}\n'
                           'func out(n: Int) -> T {\n    return match pick(n) {\n        Maybe.Some(y) -> y\n'
                           '        Maybe.None -> mkv(2)\n    }\n}\n'),
    'return_match_opt': ('    val w = out(1)\n    val u = out(0)\n',
                         'enum Maybe { None, Some(T) }\nfunc pick(i: Int) -> Maybe {\n'
                         '    if i > 0 { return Maybe.Some(mkv(i)) }\n    return Maybe.None\n}\n'
                         'func out(n: Int) -> T? {\n    return match pick(n) {\n        Maybe.Some(y) -> y\n'
                         '        Maybe.None -> null\n    }\n}\n'),
    'return_match_result': ('    val w = out(1)\n    val u = out(0)\n',
                            'func pick(i: Int) -> Result[T, String] {\n    if i > 0 { return Result.Ok(mkv(i)) }\n'
                            '    return Result.Err("no value for the number {i}, a text for the heap")\n}\n'
                            'func out(n: Int) -> T {\n    val held = mkv(n + 10)\n    return match pick(n) {\n'
                            '        Result.Ok(y) -> {\n            val here = mkv(n + 20)\n            y\n        }\n'
                            '        Result.Err(e) -> mkv(2)\n    }\n}\n'),
    'return_match_nested': ('    val w = out(1)\n    val u = out(0)\n',
                            'enum Maybe { None, Some(T) }\nfunc pick(i: Int) -> Maybe {\n'
                            '    if i > 0 { return Maybe.Some(mkv(i)) }\n    return Maybe.None\n}\n'
                            'func out(n: Int) -> T {\n    for i in range(3) {\n        if i == 1 {\n'
                            '            return match pick(n + 3) {\n                Maybe.Some(y) -> match pick(n) {\n'
                            '                    Maybe.Some(z) -> z\n                    Maybe.None -> mkv(2)\n'
                            '                }\n                Maybe.None -> mkv(5)\n            }\n        }\n    }\n'
                            '    return mkv(6)\n}\n'),
}
ALL_KINDS = {**KINDS, **RETURN_KINDS}
OPTIONALS = ('opt', 'optslot', 'optres', 'optholder', 'opthas')


def unwritable_return(kind, way):
    if kind == 'res' and way in ('return_own', 'return_own_var', 'return_own_part'):
        return True                     # E0286 also for a local: written `return v.take()`
    if way.endswith('narrowed'):
        return kind not in OPTIONALS
    if kind in OPTIONALS and way.endswith('_opt'):
        return True                     # no optional of an optional
    if kind in ('tuple', 'restuple') and ('loop' in way and 'map' not in way or way == 'return_lambda_map'):
        return True                     # no list of tuples (E0202)
    return False


# The ways such a value moves: the body of main and the declarations.
MOVES = {
    'take_bind': ('    var v: T = mkv(1)\n    val w = v.take()\n', ''),
    'take_push': (VAL + '    var xs: [T] = []\n    xs.push(v.take())\n', ''),
    'take_field': (VAL + '    val w = Wrap(v.take())\n', 'Wrap'),
    'take_reassign': ('    var v: T = mkv(1)\n    val w = v.take()\n    v = mkv(2)\n', ''),
    'take_heap': (VAL + '    val h = heap v.take()\n    free h\n', ''),
    'take_lock': (VAL + '    val mu: Mutex[T] = Mutex(v.take())\n', ''),
    'take_in_loop': ('    var v: T = mkv(1)\n    var xs: [T] = []\n    for i in range(2) {\n'
                     '        xs.push(v.take())\n        v = mkv(i + 5)\n    }\n', ''),
    'match_fresh': ('    val x = match pick(1) {\n        Maybe.Some(y) -> y\n'
                    '        Maybe.None -> mkv(2)\n    }\n', 'Maybe'),
}
MOVE_KINDS = ('holder', 'desk', 'slot', 'wslot', 'optslot', 'farr', 'keeper')
# (no enum payload of an optional type is written here)
# (`heap` of an interface value does not build, with or without the move: #2939)
MOVE_SKIP = {('optslot', 'match_fresh'), ('keeper', 'take_heap')}

# The explicit copies a value that can be copied is given.
CONTROL_WAYS = ('mutex_get', 'read_get', 'write_get', 'mutex_get_copy', 'read_get_copy',
                'mutex_get_generic', 'copy', 'field_copy', 'wrap_copy', 'param_copy',
                'opt_copy', 'tuple_copy', 'list_get_copy', 'list_index_copy', 'list_for_copy',
                'map_get_copy', 'map_for_copy', 'list_copy', 'map_copy', 'map_values',
                'map_get_or_copy', 'global_copy', 'global_mutex_get', 'global_lambda_copy',
                'global_lambda_mutex_get', 'heap', 'heap_field', 'heap_index')
# (an interface value is not copied by naming it: E0328 asks for copy())
CONTROL_SKIP = {('label', 'mutex_get'), ('label', 'read_get'), ('label', 'write_get'),
                ('label', 'mutex_get_generic'), ('label', 'global_mutex_get'),
                ('label', 'global_lambda_mutex_get'),
                ('label', 'heap'), ('label', 'heap_field'), ('label', 'heap_index')}


def program(kinds, kind, way):
    ty, fresh = kinds[kind]
    returns = RETURNS.get(way) or RETURN_MOVES.get(way)
    body, needs = returns or (WAYS[way] if way in WAYS else MOVES[way])
    out = [f'-- generated by nocopy_copy_matrix.py: {kind} {way}\n', PRELUDE]
    if returns:
        out.append(needs)
        if way.endswith('narrowed'):
            out.append(f'func mkn(i: Int) -> N {{ return {fresh.replace("I", "i")} }}\n')
    else:
        out += [DECLS[name] for name in needs.split()]
    out.append(f'func mkv(i: Int) -> T {{ return {fresh.replace("I", "i")} }}\n')
    out.append('func main() {\n' + body + '    println("end")\n}\n')
    if returns:
        out = [part if part is PRELUDE else re.sub(r'\bN\b', ty.rstrip('?'), part) for part in out]
    return ''.join(part if part is PRELUDE else re.sub(r'\bT\b', ty, part) for part in out)


def run(cmd, timeout=180):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
        return p.returncode, p.stdout.decode('utf-8', 'replace'), p.stderr.decode('utf-8', 'replace')
    except subprocess.TimeoutExpired:
        return 124, '', 'timeout'


def verdicts(ironc, path):
    """Per mode: 'accepted', or the set of error codes."""
    res = []
    for _mode, flags in MODES:
        rc, out, err = run([ironc, 'check', '--borrow-check=off', path] + flags)
        if rc == 124:
            res.append({'timeout'})
        elif rc == 0:
            res.append('accepted')
        else:
            res.append(set(CODE_RE.findall(out + err)) or {'E????'})
    return res


def reject_cell(ironc, work, kind, way):
    """('ok' | 'accepted' | 'other', detail) for a cell that must be rejected."""
    path = os.path.join(work, f'{kind}__{way}.iron')
    with open(path, 'w') as f:
        f.write(program(ALL_KINDS, kind, way))
    vs = verdicts(ironc, path)
    if any(v == 'accepted' for v in vs):
        return 'accepted', ' '.join(m for (m, _), v in zip(MODES, vs) if v == 'accepted')
    for (mode, _), v in zip(MODES, vs):
        if not (v & REJECTED) or (v - REJECTED):
            return 'other', f'{mode}: {",".join(sorted(v))}'
    return 'ok', ''


def control_cell(ironc, work, kinds, kind, way, valgrind):
    path = os.path.join(work, f'{kind}__{way}.iron')
    with open(path, 'w') as f:
        f.write(program(kinds, kind, way))
    vs = verdicts(ironc, path)
    for (mode, _), v in zip(MODES, vs):
        if v != 'accepted':
            return 'rejected', f'{mode}: {",".join(sorted(v))}'
    binary = path[:-5]
    rc, out, err = run([ironc, 'build', '--borrow-check=off', path, '-o', binary])
    if rc != 0:
        return 'build', (out + err)[-400:]
    cmd = [binary]
    if valgrind:
        cmd = ['valgrind', '--quiet', '--error-exitcode=97', '--leak-check=full',
               '--errors-for-leak-kinds=definite,indirect'] + cmd
    rc, out, err = run(cmd, timeout=600)
    if rc != 0 or 'end' not in out:
        return 'run', f'rc={rc} {err[-300:]}'
    drops = re.findall(r'^drop (\d+)$', out, re.M)
    if len(drops) != len(set(drops)):
        return 'run', f'a value is dropped twice: {drops}'
    return 'ok', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    ap.add_argument('--list', action='store_true')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    valgrind = not args.no_valgrind and shutil.which('valgrind') is not None

    cells = [(k, w) for k in KINDS for w in WAYS
             if not unwritable(k, w) and args.only in f'{k}__{w}']
    cells += [(k, w) for k in ALL_KINDS for w in RETURNS
              if not unwritable_return(k, w) and args.only in f'{k}__{w}']
    controls = [(k, w) for k in CONTROLS if k not in HANDLES for w in CONTROL_WAYS
                if (k, w) not in CONTROL_SKIP and args.only in f'{k}__{w}']
    controls += [(k, w) for k in HANDLES for w in HANDLE_WAYS if args.only in f'{k}__{w}']
    moves = [(k, w) for k in MOVE_KINDS for w in MOVES
             if (k, w) not in MOVE_SKIP and args.only in f'{k}__{w}']
    moves += [(k, w) for k in ALL_KINDS for w in RETURN_MOVES
              if not unwritable_return(k, w) and args.only in f'{k}__{w}']
    if args.list:
        for k, w in cells:
            print(f'{k}__{w}', f'#{KNOWN[(k, w)]}' if (k, w) in KNOWN else 'reject')
        for k, w in controls + moves:
            print(f'{k}__{w}', 'run')
        return 0

    work = args.keep or tempfile.mkdtemp(prefix='nocopy_copy_matrix_')
    os.makedirs(work, exist_ok=True)
    failures = []
    accepted_wrongly = 0
    known_seen = 0
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            rej = {c: pool.submit(reject_cell, ironc, work, c[0], c[1]) for c in cells}
            ctl = {}
            if not args.expect_broken:
                ctl = {c: pool.submit(control_cell, ironc, work, CONTROLS, c[0], c[1], valgrind)
                       for c in controls}
                ctl.update({c: pool.submit(control_cell, ironc, work, ALL_KINDS, c[0], c[1], valgrind)
                            for c in moves})
            for (k, w), fut in rej.items():
                what, detail = fut.result()
                name = f'{k}__{w}'
                issue = KNOWN.get((k, w))
                if issue:
                    if what == 'accepted':
                        known_seen += 1
                    elif not args.expect_broken:
                        failures.append(f'{name}: listed for #{issue} and no longer accepted '
                                        f'({what} {detail}): remove it from KNOWN')
                elif what == 'accepted':
                    accepted_wrongly += 1
                    if not args.expect_broken:
                        failures.append(f'{name}: accepted ({detail}); the value has no copy')
                elif what == 'other' and not args.expect_broken:
                    failures.append(f'{name}: rejected, but not as a copy ({detail})')
            for (k, w), fut in ctl.items():
                what, detail = fut.result()
                if what != 'ok':
                    failures.append(f'{k}__{w}: a copy of a value that can be copied, or a move: '
                                    f'{what} {detail}')
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)

    print(f'{len(cells)} cells that must be rejected ({known_seen} held by an open issue), '
          f'{len(ctl)} that must run' + ('' if valgrind else ' (no valgrind)'))
    if args.expect_broken:
        print(f'{accepted_wrongly} cells are accepted by this compiler')
        if accepted_wrongly == 0:
            print('nocopy_copy_matrix FAILED: --expect-broken and nothing is accepted')
            return 1
        print('nocopy_copy_matrix OK')
        return 0
    for line in failures:
        print('FAIL', line)
    if failures:
        print(f'nocopy_copy_matrix FAILED: {len(failures)}')
        return 1
    print('nocopy_copy_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
