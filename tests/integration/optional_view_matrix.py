#!/usr/bin/env python3
"""A view of an array stored in an optional value, and code the function
calls that ends that value (#3021).

An array of fixed size, or a bounded vector of elements that own nothing,
lies where it sits: a view of it reads the elements that are there, and an
array that is replaced puts others of the same type in their place, which
the manual accepts. In an optional value there may be none after the change:
the optional is set to null, or what it is in is replaced by a value whose
optional is null. This writes one program for every

  route   how the array is reached and who holds the view (ROUTES)
  change  what the code that is called does (CHANGES)

with an array of two objects that own a String, and for a few of them every
KIND of array. For every program:

  - the verdict of `ironc check` in the three modes and what the program does
    when it is built with --no-borrow-check are its line in
    optional_view_matrix.expected: clean, stop (a run-time check stops it),
    invalid (valgrind reports an error), emptied (it prints an element that is
    empty);
  - a program that the unchecked mode accepts is clean or stops: nothing else
    stands between a view and what it reads;
  - a program that is accepted with the checker on is clean, unless KNOWN
    says why it stops;
  - the same program without the change is accepted in the three modes and
    prints two elements.

Usage: optional_view_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--no-valgrind] [--write] [--expect-broken]
--write: write the expected table from what this compiler does.
--expect-broken: for a compiler without the fix; counts the programs that
fail and fails if none does.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXPECTED = os.path.join(HERE, 'optional_view_matrix.expected')
MODES = (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict'])

# Programs accepted with the checker on that stop at run time, and why.
KNOWN = {}

# name: (type of the array, its value from `k`, how an element is printed, element)
KINDS = {
    'fixed_objs': ('[P; 2]', '[P(k), P(k + 1)]', 'x.name.upper()', 'P'),
    'fixed_ints': ('[Int; 2]', '[k, k + 1]', '"{x}"', 'Int'),
    'bounded_objs': ('[P; <=4]', '[P(k), P(k + 1)]', 'x.name.upper()', 'P'),
    'bounded_ints': ('[Int; <=4]', '[k, k + 1]', '"{x}"', 'Int'),
    'list_objs': ('[P]', '[P(k), P(k + 1)]', 'x.name.upper()', 'P'),
    'text': ('String', 'name(k)', '"{x}"', 'UInt8'),
}

PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object P {
    var name: String
    init(i: Int) { self.name = name(i) }
}
object El {
    var arr: %(type)s
    init(k: Int) { self.arr = %(value)s }
%(el_extra)s}
object Desk {
    var e: El?
    init(k: Int) {
        self.e = null
        if k > 0 { self.e = El(k) }
    }
%(desk_extra)s}
func pick(k: Int) -> El? {
    if k > 0 { return El(k) }
    return null
}
func show(v: View[%(elem)s]) {
    @change()@
    for x in v { println(%(use)s) }
}
'''

# How the view is taken and held. `%V` is the call that makes the view.
# Each: (extra methods of El, extra methods of Desk, declarations, the body
# of main, where the optional is). `gd` is the object with the optional.
GLOBAL = 'var gd: Desk = Desk(5)\n'
ROUTE_RUN = '    func run() { if self.e != null { show(self.e.arr%V) } }\n'
ROUTES = {
    # A method of the holder gives the view to a function.
    'method_lent': ('', '    func run() { if self.e != null { show(self.e.arr%V) } }\n',
                    GLOBAL, 'gd.run()', 'gd.e'),
    # The view is bound to a `val` in the method.
    'method_val': ('', '''    func run() {
        if self.e != null {
            val v = self.e.arr%V
            @change()@
            for x in v { println(%(use)s) }
        }
    }
''', GLOBAL, 'gd.run()', 'gd.e'),
    # The object is given to a `var` parameter.
    'holder_param': ('', '', GLOBAL +
                     'func go(var d: Desk) { if d.e != null { show(d.e.arr%V) } }\n',
                     'go(gd)', 'gd.e'),
    # The optional itself is given to a `var` parameter.
    'optional_param': ('', '', GLOBAL +
                       'func go(var e: El?) { if e != null { show(e.arr%V) } }\n',
                       'go(gd.e)', 'gd.e'),
    # The same for an optional that is a global of its own.
    'global_optional': ('', '', 'var ge: El? = El(5)\n'
                        'func go(var e: El?) { if e != null { show(e.arr%V) } }\n',
                        'go(ge)', 'ge'),
    # What the null check found is given to a `var` parameter.
    'value_param': ('', '    func run() { if self.e != null { go(self.e) } }\n', GLOBAL +
                    'func go(var e: El) { show(e.arr%V) }\n', 'gd.run()', 'gd.e'),
    # It is the receiver of a method that takes the view.
    'value_method': ('    func out() { show(self.arr%V) }\n',
                     '    func run() { if self.e != null { self.e.out() } }\n',
                     GLOBAL, 'gd.run()', 'gd.e'),
    # The object with the optional is a field of another one.
    'nested': ('', '', '''object Room {
    var d: Desk
    init(k: Int) { self.d = Desk(k) }
    func run() { if self.d.e != null { show(self.d.e.arr%V) } }
}
var gr: Room = Room(5)
''', 'gr.run()', 'gr.d.e'),
    # Under a second optional.
    'two_optionals': ('', '', '''object Room {
    var d: Desk?
    init(k: Int) { self.d = Desk(k) }
    func run() {
        if self.d != null {
            if self.d.e != null { show(self.d.e.arr%V) }
        }
    }
}
var gr: Room = Room(5)
func inner(var d: Desk?) { %Mif d != null { %C } }
''', 'gr.run()', 'd.e'),
    # The object is an element of a list.
    'in_list': ('', '    func run() { if self.e != null { show(self.e.arr%V) } }\n',
                'var gs: [Desk] = [Desk(5), Desk(6)]\n', 'gs[0].run()', 'gs[0].e'),
    # The object is an element of an array of fixed size.
    'in_array': ('', '    func run() { if self.e != null { show(self.e.arr%V) } }\n',
                 'var gs: [Desk; 2] = [Desk(5), Desk(6)]\n', 'gs[0].run()', 'gs[0].e'),
    # Through a view of the objects: the array lies in an element of it.
    'through_view': ('', '', '''var gs: [Desk; 1] = [Desk(5)]
func go(m: View[Desk]) {
    for d in m { look(d) }
}
func look(d: Desk) {
    if d.e != null { show(d.e.arr%V) }
}
''', 'go(gs.view())', 'gs[0].e'),
    # A function gives the view back.
    'returned': ('', '    func run() {\n        if self.e != null {\n            val v = part(self.e.arr%V)\n'
                 '            @change()@\n            for x in v { println(%(use)s) }\n        }\n    }\n',
                 GLOBAL + 'func part(v: View[%(elem)s]) -> View[%(elem)s] { return v }\n',
                 'gd.run()', 'gd.e'),
    # A function value makes the change.
    'fvalue': ('', '''    func run(f: func() -> Void) {
        if self.e != null {
            val v = self.e.arr%V
            @f()@
            for x in v { println(%(use)s) }
        }
    }
''', GLOBAL, 'gd.run(change)', 'gd.e'),
    # A lambda does.
    'lambda': ('', '''    func run(f: func() -> Void) {
        if self.e != null {
            val v = self.e.arr%V
            @f()@
            for x in v { println(%(use)s) }
        }
    }
''', GLOBAL, 'gd.run(func() { change() })', 'gd.e'),
    # A method called through an interface does.
    'interface': ('', '''    func run(a: Act) {
        if self.e != null {
            val v = self.e.arr%V
            @a.act()@
            for x in v { println(%(use)s) }
        }
    }
''', '''interface Act { readonly func act() }
object Doer impl Act {
    var k: Int
    init() { self.k = 1 }
    readonly func act() { change() }
}
object Idle impl Act {
    var k: Int
    init() { self.k = 1 }
    readonly func act() { val z = self.k }
}
func actor(n: Int) -> Act {
    if n > 0 { return Doer() }
    return Idle()
}
''' + GLOBAL, 'val a: Act = actor(1)\n    gd.run(a)', 'gd.e'),
    # The object is behind a `shared` handle that is a global.
    'shared_global': ('', ROUTE_RUN, 'val h: shared Desk = shared Desk(5)\n', 'h.run()', 'h.e'),
    # Or behind one in a field, which has no name (#2963 is about the
    # unchecked build).
    'shared_field': ('', ROUTE_RUN, '''object Room {
    var d: shared Desk
    init(d: shared Desk) { self.d = d }
}
var gr: Room = Room(shared Desk(5))
''', 'gr.d.run()', 'gr.d.e'),
    # A `var` view, which may be one of two.
    'var_view': ('', '', GLOBAL + '''func go(var d: Desk) {
    val spare = El(1)
    if d.e != null {
        var v = d.e.arr%V
        if v.len() > 900 { v = spare.arr%V }
        show(v)
    }
}
''', 'go(gd)', 'gd.e'),
    # An element of a view: the array lies in an element of an array that
    # is in the optional.
    'view_element': ('', '', '''object Many {
    var els: [El; 2]
    init(k: Int) { self.els = [El(k), El(k + 2)] }
}
func inner(r: View[El]) { show(r[1].arr%V) }
object Hall {
    var m: Many?
    init(k: Int) {
        self.m = null
        if k > 0 { self.m = Many(k) }
    }
    func run() { if self.m != null { inner(self.m.els.view()) } }
}
var gh: Hall = Hall(5)
''', 'gh.run()', 'gh.m'),
    # The optional is the array itself.
    'optional_array': ('', '', '''object Shelf {
    var a: %(type)s?
    init(k: Int) {
        self.a = null
        if k > 0 { self.a = %(value)s }
    }
    func run() { if self.a != null { show(self.a%V) } }
}
var gs: Shelf = Shelf(5)
''', 'gs.run()', 'gs.a'),
    # The optional is the value of a type parameter.
    'generic': ('', '', '''object Cell[T] {
    var v: T
    init(v: T) { self.v = v }
}
var gc: Cell[El?] = Cell[El?](El(5))
func go(var c: Cell[El?]) { if c.v != null { show(c.v.arr%V) } }
''', 'go(gc)', 'gc.v'),
}

# What `change` does to the optional `%O` (and helpers).
CHANGES = {
    'null': ('%O = null', ''),
    'refill': ('%O = El(7)', ''),
    'maybe_null': ('%O = pick(0)', ''),
    'maybe_value': ('%O = pick(7)', ''),
    'var_null': ('clear(%O)', 'func clear(var o: El?) { o = null }\n'),
    'var_refill': ('refresh(%O)', 'func refresh(var o: El?) { o = El(7) }\n'),
    # (Only a value that is never copied has a take().)
    'take': ('empty(%O)', 'func empty(var o: El?) { val was = o.take() }\n'),
    # Two optionals change places.
    'swap': ('swap_with(%O, spare)', '''var spare: El? = null
func swap_with(var a: El?, var b: El?) {
    val t = a
    a = b
    b = t
}
'''),
    # A function of a type parameter assigns it.
    'generic_set': ('put(%O, spare)', '''var spare: El? = null
func put[T](var a: T, b: T) { a = b }
'''),
    # The `drop` block of a value that ends.
    'drop_block': ('val t = Bell()', '''object Bell {
    var k: Int
    init() { self.k = 0 }
    drop { %O = null }
}
'''),
    'above': (None, ''),
    'above_filled': (None, ''),
    # The array alone is given another value.
    'array': ('renew(%O)', '''func renew(var o: El?) {
    val other = El(7)
    if o != null { o.arr = other.arr }
}
'''),
    # The change is a write through a writable view of the objects: one the
    # function is given, one that a function returned (#2906), and one that a
    # function value is given.
    'through_mut': ('through(gs.view_mut())', 'func through(m: ViewMut[Desk]) { m[0].e = null }\n'),
    'through_mut_refill': ('through(gs.view_mut())',
                           'func through(m: ViewMut[Desk]) { m[0].e = El(7) }\n'),
    'through_result': ('through(desks(gs))', '''func through(m: ViewMut[Desk]) { m[0].e = null }
func desks(var p: %D) -> ViewMut[Desk] { return p.view_mut() }
'''),
    'through_result_refill': ('through(desks(gs))', '''func through(m: ViewMut[Desk]) { m[0].e = El(7) }
func desks(var p: %D) -> ViewMut[Desk] { return p.view_mut() }
'''),
    'through_given': ('hand(through)', '''func through(m: ViewMut[Desk]) { m[0].e = null }
func hand(f: func(ViewMut[Desk]) -> Void) { f(gs.view_mut()) }
'''),
}
# The type of the list of objects, for the changes that name it.
DESKS = {'in_list': '[Desk]', 'in_array': '[Desk; 2]'}
ABOVE = {'gd.e': 'gd = Desk(%d)', 'gr.d.e': 'gr.d = Desk(%d)', 'gs[0].e': 'gs[0] = Desk(%d)',
         'd.e': 'd = Desk(%d)', 'gh.m': 'gh = Hall(%d)', 'gs.a': 'gs = Shelf(%d)', 'gr.d.e': 'gr.d = Desk(%d)'}


# A view behind a `shared` handle that has no name is left to the checker by
# a build without the checker, whatever it is a view of: #2963. Its verdict there is not
# part of the table.
DEFAULT_OPEN = ('shared_field',)


def program(route, change, kind='fixed_objs'):
    el_extra, desk_extra, decls, main, opt = ROUTES[route]
    typ, value, use, elem = KINDS[kind]
    stmt, helper = CHANGES[change]
    if change.startswith('above'):
        if opt not in ABOVE:
            return None
        stmt = ABOVE[opt] % (0 if change == 'above' else 7)
    if change.startswith('through_'):
        if route not in DESKS:
            return None
        helper = helper.replace('%D', DESKS[route])
    stmt = stmt.replace('%O', opt)
    helper = helper.replace('%O', opt)
    if route == 'generic' and change == 'take':
        return None
    if opt == 'gh.m':
        if change in ('take', 'array', 'swap', 'generic_set'):
            return None
        stmt = stmt.replace('El(', 'Many(').replace('pick(', 'pick_many(')
        helper = helper.replace('El', 'Many') + '''func pick_many(k: Int) -> Many? {
    if k > 0 { return Many(k) }
    return null
}
'''
    if route == 'optional_array':
        if change not in ('null', 'refill', 'var_null', 'var_refill', 'above', 'above_filled'):
            return None
        helper = helper.replace('El(7)', value.replace('k', '7'))
        stmt = stmt.replace('El(7)', value.replace('k', '7'))
        helper = helper.replace('El', typ)
    if route == 'two_optionals' and change == 'drop_block':
        return None
    if route.startswith('shared_') and change.startswith('above'):
        return None
    if '%C' in decls:
        made_first = ''
        for made in ('El(7)', 'Desk(7)', 'Desk(0)', 'pick(7)', 'pick(0)'):
            if stmt.endswith('= ' + made):
                made_first, stmt = f'val made = {made}  ', stmt[:-len(made)] + 'made'
        decls = decls.replace('%C', stmt).replace('%M', made_first)
        stmt = 'inner(gr.d)'
    fields = dict(type=typ, value=value, use=use, elem=elem)
    fields['el_extra'] = el_extra.replace('%V', '@@V') % fields
    fields['desk_extra'] = desk_extra.replace('%V', '@@V') % fields
    pre = PRE.replace('object El', 'nocopy object El') if change == 'take' else PRE
    text = pre % fields + decls.replace('%V', '@@V') % fields + helper
    text += f'func change() {{ {stmt} }}\nfunc main() {{\n    {main}\n}}\n'
    return text.replace('@@V', '.bytes()' if kind == 'text' else '.view()')


def cells():
    for route in ROUTES:
        for change in CHANGES:
            p = program(route, change)
            if p:
                yield f'{route}__{change}', p
    for kind in KINDS:
        if kind == 'fixed_objs':
            continue
        for route in ('method_lent', 'method_val', 'value_param', 'in_array', 'optional_array'):
            for change in ('null', 'refill', 'above'):
                yield f'{kind}__{route}__{change}', program(route, change, kind)


CALL = re.compile(r'@([a-z.]+\(\))@')


def verdict(ironc, path):
    out = []
    for m in MODES:
        r = subprocess.run([ironc, 'check'] + m + [path], capture_output=True, timeout=300)
        codes = sorted(set(re.findall(rb'error\[(E\d+)\]', r.stdout + r.stderr)))
        out.append('ok' if r.returncode == 0 else b','.join(codes).decode() or f'rc{r.returncode}')
    return '/'.join(out)


def outcome(ironc, path, valgrind):
    binary = path[:-5] + '.bin'
    r = subprocess.run([ironc, 'build', '--no-borrow-check', path, '-o', binary],
                       capture_output=True, timeout=600)
    if r.returncode != 0:
        return 'nobuild', (r.stdout + r.stderr).decode(errors='replace')
    cmd = (['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [binary]
    got = subprocess.run(cmd, capture_output=True, timeout=300)
    os.remove(binary)
    detail = (got.stdout + got.stderr).decode(errors='replace')[-1500:]
    if got.returncode == 77 or b'Invalid ' in got.stderr:
        return 'invalid', detail
    if b'iron: ' in got.stderr or got.returncode != 0:
        return 'stop', detail
    shown = got.stdout.split(b'\n')[:-1]
    if len(shown) < 2 or any(l in (b'', b'0') for l in shown):
        return 'emptied', detail
    return 'clean', detail


def run_cell(job):
    ironc, work, name, prog, valgrind = job
    path = os.path.join(work, name + '.iron')
    ref = os.path.join(work, name + '.ref.iron')
    with open(path, 'w') as f:
        f.write(CALL.sub(r'\1', prog))
    with open(ref, 'w') as f:
        f.write(CALL.sub('val idle = 1', prog))
    what, detail = outcome(ironc, path, valgrind)
    return (name, verdict(ironc, path), what, detail, verdict(ironc, ref),
            outcome(ironc, ref, False)[0])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--write', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    valgrind = not a.no_valgrind and shutil.which('valgrind') is not None
    work = a.keep or tempfile.mkdtemp(prefix='optional_view_')
    os.makedirs(work, exist_ok=True)
    expected = {}
    if os.path.exists(EXPECTED):
        for line in open(EXPECTED):
            if line.strip() and not line.startswith('#'):
                name, v, what = line.split()
                expected[name] = (v, what)
    jobs = [(a.ironc, work, n, p, valgrind) for n, p in cells() if a.only in n]
    failures, table = [], []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, v, what, detail, rv, rwhat in ex.map(run_cell, jobs):
            default, on = v.split('/')[:2]
            if name.split('__')[0] in DEFAULT_OPEN:
                default = 'open'
                v = '/'.join(['open'] + v.split('/')[1:])
            table.append((name, v, what))
            if rv != 'ok/ok/ok' or rwhat != 'clean':
                failures.append((name, 'reference', f'without the change it is {rv} {rwhat}'))
            if default == 'ok' and what not in ('clean', 'stop'):
                failures.append((name, 'default', f'accepted by a build without the checker, and it is {what}\n{detail}'))
            if on == 'ok' and what != 'clean' and name not in KNOWN:
                failures.append((name, 'accepted', f'accepted with the checker on, and it is {what}\n{detail}'))
            if name in KNOWN and (on != 'ok' or what == 'clean'):
                failures.append((name, 'known', f'is {v} {what} now: take it out of KNOWN'))
            if not a.write and not a.expect_broken:
                want = expected.get(name)
                same_run = want and (want[1] == what or (not valgrind and want[1] == 'invalid'))
                if not want or want[0] != v or not same_run:
                    failures.append((name, 'table', f'{v} {what}, expected {want}'))
    if a.write:
        with open(EXPECTED, 'w') as f:
            f.write('# program, `ironc check` without the checker / --borrow-check=on / strict,\n'
                    '# and what it does when built with --no-borrow-check (under valgrind).\n'
                    '# Written by optional_view_matrix.py --write.\n')
            for name, v, what in sorted(table):
                f.write(f'{name} {v} {what}\n')
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, status, detail in failures:
        print(f'FAIL {name}: {status}\n{detail}\n')
    if a.expect_broken:
        print(f'optional_view_matrix: {len(failures)} failures in {len(jobs)} programs without the fix')
        if failures:
            print('optional_view_matrix BROKEN-AS-EXPECTED')
            return 0
        return 1
    if failures:
        print(f'optional_view_matrix: {len(failures)} failures in {len(jobs)} programs')
        return 1
    print(f'optional_view_matrix OK ({len(jobs)} programs{"" if valgrind else ", no valgrind"})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
