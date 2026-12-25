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
(E0286, or E0328 where the list rule answers first), in the default mode,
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

Such a value moves instead: `take()` of a local binding (manual 6.8.1) and
the payload of a `match` on a fresh value. The MOVES of the kinds that
keep the part run under valgrind like the controls: each `drop` block
runs once.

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

MODES = (('default', []), ('on', ['--borrow-check=on']), ('strict', ['--borrow-check=strict']))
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
    'return_param': (VAL + '    val w = back(v)\n', 'back'),
    'return_global': ('    val w = get_global()\n', 'G get_global'),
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
    'back': 'func back(v: T) -> T { return v }\n',
    'G': 'val G: T = mkv(7)\n',
    'get_global': 'func get_global() -> T { return G }\n',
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
#   #2784  `return x` of a parameter or a global that is not a list place
KNOWN = {}
for _k in ('slot', 'wslot', 'optslot', 'farr'):
    KNOWN[(_k, 'return_param')] = 2784
    KNOWN[(_k, 'return_global')] = 2784
KNOWN[('holder', 'return_global')] = 2784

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
    body, needs = WAYS[way] if way in WAYS else MOVES[way]
    out = [f'-- generated by nocopy_copy_matrix.py: {kind} {way}\n', PRELUDE]
    for name in needs.split():
        out.append(DECLS[name])
    out.append(f'func mkv(i: Int) -> T {{ return {fresh.replace("I", "i")} }}\n')
    out.append('func main() {\n' + body + '    println("end")\n}\n')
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
        rc, out, err = run([ironc, 'check', path] + flags)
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
        f.write(program(KINDS, kind, way))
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
    rc, out, err = run([ironc, 'build', path, '-o', binary])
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
    controls = [(k, w) for k in CONTROLS if k not in HANDLES for w in CONTROL_WAYS
                if (k, w) not in CONTROL_SKIP and args.only in f'{k}__{w}']
    controls += [(k, w) for k in HANDLES for w in HANDLE_WAYS if args.only in f'{k}__{w}']
    moves = [(k, w) for k in MOVE_KINDS for w in MOVES
             if (k, w) not in MOVE_SKIP and args.only in f'{k}__{w}']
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
                ctl.update({c: pool.submit(control_cell, ironc, work, KINDS, c[0], c[1], valgrind)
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
