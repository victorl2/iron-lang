#!/usr/bin/env python3
"""A call is lent an interface value whose implementor holds an object
declared `nocopy`, and reads a copy of its bytes. While the call runs the
value is replaced, cleared or thrown away where the caller keeps it, and
the value that lies there next is changed (#2577). One program per cell,
built with the checker off and run under valgrind.

    value_replaced_matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING]

`run`: the callee keeps the value it was given and nobody can change that
one any more, so the program must end normally and the callee must have read
the value as it was at the call. `stop`: the object changed is the one the
callee has a copy of (also after it was handed out and stored again), so the
program must stop. Every cell is run for three kinds of the object: one that
owns nothing (`plain`: nothing releases it, so no hold is parked for the
call), one that owns memory (`mem`) and one with a `drop` block (`drop`).
Those two stop where the plain one need not: the element of a list a call was
lent may not leave the list, and a `drop` block may not run under the call.
"""
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STOPS = ('an object that is in use was changed',
         'a part of a value that is in use was released',
         'list changed while',
         'of an element that is in use',
         'take() of a value that is in use')

KINDS = {
    'plain': ('', '', ''),
    'mem': ('    var s: String\n', '  self.s = "a name that is long enough for the heap {i}"', ''),
    'drop': ('', '', '    drop { }\n'),
}

DECLS = '''nocopy object Conn {
    var open: Bool
    var id: Int
@FIELD@    init(i: Int) { self.open = true  self.id = i@SET@ }
    func close() { self.open = false }
    readonly func usable() -> Bool { return self.open }
@DROP@}
interface Link {
    readonly func usable() -> Bool
    readonly func num() -> Int
    func close()
}
object Tcp impl Link {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func usable() -> Bool { return self.c.usable() }
    readonly func num() -> Int { return self.c.id }
    func close() { self.c.close() }
}
object H {
    var l: Link
    init(i: Int) { self.l = Tcp(i) }
    func renew(i: Int) { self.l = Tcp(i) }
}
object O {
    var h: H
    var m: H?
    var a: [Link; 2]
    init(i: Int) { self.h = H(i)  self.m = H(i)  self.a = [Tcp(i), Tcp(i + 1)] }
    func new_a() { self.a = [Tcp(8), Tcp(9)] }
    func new_h() { self.h = H(8) }
    func new_m() { self.m = null  self.m = H(8) }
}
func use(l: Link, f: func() -> Void) -> String {
    f()
    return "{l.usable()} {l.num()}"
}
func use_h(h: H, f: func() -> Void) -> String {
    f()
    return "{h.l.usable()} {h.l.num()}"
}
var gl: Link = Tcp(0)
func put(var to: Link) { to = Tcp(8) }
func put_h(var to: H) { to = H(8) }
'''

# The same with the interface value two levels down: what a method of `Wrap`
# changes lies in its own bytes, or in the cell of a large implementor.
NESTED = '''nocopy object Conn {
    var open: Bool
    var id: Int
@FIELD@    init(i: Int) { self.open = true  self.id = i@SET@ }
    func close() { self.open = false }
    readonly func usable() -> Bool { return self.open }
@DROP@}
interface Link {
    readonly func state() -> String
    func close()
}
object Tcp impl Link {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func state() -> String { return "{self.c.usable()} {self.c.id}" }
    func close() { self.c.close() }
}
object Big impl Link {
    var open: Bool
    var id: Int
@PAD@    init(i: Int) { self.open = true  self.id = i@PADSET@ }
    readonly func state() -> String { return "{self.open} {self.id}" }
    func close() { self.open = false }
}
object BigConn impl Link {
    var c: Conn
@PAD@    init(i: Int) { self.c = Conn(i)@PADSET@ }
    readonly func state() -> String { return "{self.c.usable()} {self.c.id}" }
    func close() { self.c.close() }
}
interface Outer {
    readonly func ostate() -> String
    func oclose()
    func count()
    func renew()
}
object Wrap impl Outer {
    var l: Link
    var n: Int
    init(k: Int) {
        if k == 0 { self.l = Tcp(1) } elif k == 1 { self.l = Big(1) } else { self.l = BigConn(1) }
        self.n = 0
    }
    readonly func ostate() -> String { return self.l.state() }
    func oclose() { self.l.close() }
    func count() { self.n += 1 }
    func renew() { self.l = Big(8)  self.l.close() }
}
object Opt impl Outer {
    var m: Tcp?
    var n: Int
    init(k: Int) { self.m = null  if k == 1 { self.m = Tcp(1) }  self.n = 0 }
    readonly func ostate() -> String {
        if self.m == null { return "true 1" }
        return self.m.state()
    }
    func oclose() { if self.m != null { self.m.close() } }
    func count() { self.n += 1 }
    func renew() { self.m = Tcp(8) }
}
object G {
    var o: Outer
    init(k: Int) { if k < 10 { self.o = Wrap(k) } else { self.o = Opt(k - 10) } }
}
func look(o: Outer, f: func() -> Void) -> String {
    f()
    return o.ostate()
}
func look_g(g: G, f: func() -> Void) -> String {
    f()
    return g.o.ostate()
}
'''

NESTED = (NESTED.replace('@PAD@', ''.join(f'    var p{i}: Int\n' for i in range(12)))
          .replace('@PADSET@', ''.join(f'  self.p{i} = i' for i in range(12))))

V = 'var l: Link = Tcp(1)'
HH = 'var h = H(1)'
X = 'var xs: [Link] = [Tcp(1), Tcp(2)]'
HS = 'var hs: [H] = [H(1), H(2)]'
B = 'var bv: [Link; <=4] = [Tcp(1), Tcp(2)]'
BH = 'var bv: [H; <=4] = [H(1), H(2)]'
A = 'var a: [Link; 2] = [Tcp(1), Tcp(2)]'
OO = 'var o = O(1)'
RUN, STOP = ('run', 'run', 'run'), ('stop', 'stop', 'stop')
ANY = ('any',) * 3
# The element a call was lent may leave its list only when it owns nothing.
LEAVES = ('run', 'stop', 'stop')
# A part with a `drop` block of a value a call was lent may not be released.
PART = ('run', 'run', 'stop')

# name: declaration, lent place, function, statements of the call, (plain, mem, drop)
CELLS = {
    'var': (V, 'l', 'use', 'l = Tcp(8)  l.close()', RUN),
    'var_twice': (V, 'l', 'use', 'l = Tcp(8)  l = Tcp(9)  l.close()', RUN),
    'var_parameter': (V, 'l', 'use', 'put(l)  l.close()', RUN),
    'global': ('gl = Tcp(1)', 'gl', 'use', 'gl = Tcp(8)  gl.close()', RUN),
    'field': (HH, 'h.l', 'use', 'h.l = Tcp(8)  h.l.close()', RUN),
    'field_by_method': (HH, 'h.l', 'use', 'h.renew(8)  h.l.close()', RUN),
    'field_of_shared': ('val s: shared H = shared H(1)', 's.l', 'use', 's.l = Tcp(8)  s.l.close()', RUN),
    'holder': (HH, 'h.l', 'use', 'h = H(8)  h.l.close()', RUN),
    'holder_parameter': (HH, 'h.l', 'use', 'put_h(h)  h.l.close()', RUN),
    'lent_holder': (HH, 'h', 'use_h', 'h = H(8)  h.l.close()', PART),
    'lent_holder_field': (HH, 'h', 'use_h', 'h.l = Tcp(8)  h.l.close()', PART),
    'inner_holder': (OO, 'o.h.l', 'use', 'o.new_h()  o.h.l.close()', RUN),
    'inner_array': (OO, 'o.a[0]', 'use', 'o.new_a()  o.a[0].close()', RUN),
    'element': (X, 'xs[0]', 'use', 'xs[0] = Tcp(8)  xs[0].close()', RUN),
    'element_set': (X, 'xs[0]', 'use', 'xs.set(0, Tcp(8))  xs[0].close()', RUN),
    'element_removed': (X, 'xs[0]', 'use', 'xs.remove(0)  xs[0].close()', LEAVES),
    'element_popped': (X, 'xs[1]', 'use', 'xs.pop()  xs.push(Tcp(8))  xs[1].close()', LEAVES),
    'element_removed_set': (X, 'xs[1]', 'use', 'xs.remove(1)  xs.push(Tcp(7))  xs[1] = Tcp(8)  xs[1].close()', LEAVES),
    'list_cleared': (X, 'xs[0]', 'use', 'xs.clear()  xs.push(Tcp(8))  xs[0].close()', LEAVES),
    'list_replaced': (X, 'xs[0]', 'use', 'xs = [Tcp(8)]  xs[0].close()', LEAVES),
    'list_replaced_often': (X, 'xs[0]', 'use', 'xs = [Tcp(6)]  xs = [Tcp(7)]  xs = [Tcp(8)]  xs[0].close()', LEAVES),
    'holders_set': (HS, 'hs[0].l', 'use', 'hs[0] = H(8)  hs[0].l.close()', RUN),
    'holders_removed': (HS, 'hs[0].l', 'use', 'hs.remove(0)  hs[0].l.close()', LEAVES),
    'holders_popped': (HS, 'hs[1].l', 'use', 'hs.pop()  hs.push(H(8))  hs[1].l.close()', LEAVES),
    'bounded_set': (B, 'bv[0]', 'use', 'bv[0] = Tcp(8)  bv[0].close()', RUN),
    'bounded_removed': (B, 'bv[0]', 'use', 'bv.remove(0)  bv[0].close()', LEAVES),
    'bounded_popped': (B, 'bv[1]', 'use', 'bv.pop()  bv.push(Tcp(8))  bv[1].close()', LEAVES),
    'bounded_cleared': (B, 'bv[0]', 'use', 'bv.clear()  bv.push(Tcp(8))  bv[0].close()', RUN),
    'bounded_holders_removed': (BH, 'bv[0].l', 'use', 'bv.remove(0)  bv[0].l.close()', LEAVES),
    'bounded_holders_popped': (BH, 'bv[1].l', 'use', 'bv.pop()  bv.push(H(8))  bv[1].l.close()', LEAVES),
    'array_set': (A, 'a[0]', 'use', 'a[0] = Tcp(8)  a[0].close()', RUN),
    'array_set_method': (A, 'a[0]', 'use', 'a.set(0, Tcp(8))  a[0].close()', RUN),
    'array_replaced': (A, 'a[0]', 'use', 'a = [Tcp(8), Tcp(9)]  a[0].close()', RUN),
    # The object the callee has a copy of is changed.
    'same_var': (V, 'l', 'use', 'l.close()', STOP),
    'same_later_call': (V, 'l', 'use', 'l = Tcp(8)  val q = use(l, func() { l.close() })  println(q)', STOP),
    'same_in_holder': (HH, 'h', 'use_h', 'h.l.close()', STOP),
    'same_other_field_replaced': (OO, 'o.h.l', 'use', 'o.m = H(8)  o.h.l.close()', STOP),
    'same_optional_stored_again': (OO, 'o.h.l', 'use', 'val t = o.m.take()  o.m = t.take()  o.h.l.close()', STOP),
    'same_other_removed': (X, 'xs[1]', 'use', 'xs.remove(0)  xs[0].close()', STOP),
    'same_other_set': (X, 'xs[1]', 'use', 'xs[0] = Tcp(8)  xs[1].close()', STOP),
    'same_popped_pushed': (X, 'xs[1]', 'use', 'val t = xs.pop()  xs.push(t.take())  xs[1].close()', STOP),
    'same_holders_other_removed': (HS, 'hs[1].l', 'use', 'hs.remove(0)  hs[0].l.close()', STOP),
    'same_holders_inserted_before': (HS, 'hs[0].l', 'use', 'hs.insert(0, H(8))  hs[1].l.close()', STOP),
    'same_holders_reversed': (HS, 'hs[0].l', 'use', 'hs.reverse()  hs[1].l.close()', STOP),
    'same_holders_popped_pushed': (HS, 'hs[1].l', 'use', 'val t = hs.pop()  hs.push(t.take())  hs[1].l.close()', STOP),
    'same_holders_pushed_back_at_once': (HS, 'hs[1].l', 'use', 'hs.push(hs.pop())  hs[1].l.close()', STOP),
    'same_holders_popped_twice': (HS, 'hs[1].l', 'use',
                                  'val t = hs.pop()  hs.pop()  hs.push(H(7))  hs.push(t.take())  hs[1].l.close()', STOP),
    'same_holders_stored_by_index': (HS, 'hs[1].l', 'use',
                                     'val t = hs.pop()  hs.push(H(7))  hs[1] = t.take()  hs[1].l.close()', STOP),
    'same_bounded_other_removed': (B, 'bv[1]', 'use', 'bv.remove(0)  bv[0].close()', STOP),
    'same_bounded_other_set': (B, 'bv[1]', 'use', 'bv[0] = Tcp(8)  bv[1].close()', STOP),
    'same_bounded_popped_pushed': (B, 'bv[1]', 'use', 'val t = bv.pop()  bv.push(t.take())  bv[1].close()', STOP),
    'same_array_other_set': (A, 'a[0]', 'use', 'a[1] = Tcp(8)  a[0].close()', STOP),
}

# Ways an object the callee has a copy of comes back to its place past
# another value that leaves. `MORE` is added to the declarations.
MORE = '''object Plain impl Link {
    var n: Int
    init(i: Int) { self.n = i }
    readonly func usable() -> Bool { return true }
    readonly func num() -> Int { return self.n }
    func close() { self.n = 77 }
}
interface Names { readonly func count() -> Int }
object Some impl Names {
    var xs: [Int]
    init(i: Int) { self.xs = [i] }
    readonly func count() -> Int { return self.xs.len() }
}
var park: Link? = null
object K {
    var l: Link?
    var keep: Bool
    init(i: Int, k: Bool) { self.l = Tcp(i)  self.keep = k }
    drop { if self.keep { park = self.l.take() } }
    func close() { if self.l != null { self.l.close() } }
}
func use_k(var k: K, f: func() -> Void) -> String {
    if k.l != null { return use(k.l, f) }
    return "null"
}
var gk: K = K(0, false)
var parks: [Link; <=4] = []
object V {
    var v: [Link; <=3]
    var how: Int
    init(how: Int) { self.v = []  self.how = how }
    drop {
        if self.how == 1 { self.v.remove(0) }
        if self.how == 2 { self.v.insert(0, Tcp(6))  self.v.pop()  self.v.remove(0) }
        if self.how == 3 { self.v.reverse() }
        if self.how == 4 { self.v.pop()  self.v.remove(0)  parks.push(Tcp(6)) }
        else { if self.how > 0 { parks.push(self.v.pop()) } }
    }
}
'''
VV = 'var v = V(@)  v.v.push(Tcp(1))  v.v.push(Tcp(2))'
VS = ('var vs: [V@T@] = [V(0), V(5)]  vs[1].v.push(Tcp(2))')
V_BACK = '  v.v.push(Tcp(7))  v.v.push(parks.pop())  v.v[1].close()'
VS_BACK = '  vs.push(V(0))  vs[1].v.push(parks.pop())  vs[1].v[0].close()'


def block_cells():
    """The `drop` block of a value that ends hands a part of it on, which comes
    back to the same place: also after the block moved the parts about."""
    for how, name in ((5, 'pop'), (1, 'remove_pop')):
        yield f'same_back_from_block_{name}', (VV.replace('@', str(how)), 'v.v[1]', 'use',
                                               'v = V(0)' + V_BACK, STOP)
    yield 'same_back_from_block_reverse', (VV.replace('@', '3'), 'v.v[0]', 'use',
                                           'v = V(0)  v.v.push(parks.pop())  v.v[0].close()', STOP)
    # (the part that ends up there is another one, which is not told apart)
    for how in (2, 4):
        yield f'other_back_from_block_{how}', (VV.replace('@', str(how)), 'v.v[1]', 'use',
                                               'v = V(0)' + V_BACK, ANY)
    for t, kind in (('', 'list'), ('; <=4', 'bounded')):
        for way in ('pop()', 'remove(1)'):
            yield f'same_back_from_{kind}_{way[:3]}', (VS.replace('@T@', t), 'vs[1].v[0]', 'use',
                                                       f'vs.{way}' + VS_BACK, STOP)
        yield f'same_back_from_{kind}_clear', (VS.replace('@T@', t), 'vs[1].v[0]', 'use',
                                               'vs.clear()  vs.push(V(0))' + VS_BACK, STOP)


KK = 'var k = K(1, true)'
MORE_CELLS = {
    # `xs.pop()` as a statement speaks for the element it hands out alone.
    'same_popped_past_unrecorded': ('var xs: [Link] = [Tcp(1), Plain(5), Tcp(2)]', 'xs[2]', 'use',
                                    'val t = xs.pop()  xs.pop()  xs.push(t.take())  xs[1].close()', STOP),
    'same_removed_past_unrecorded': ('var xs: [Link] = [Tcp(1), Plain(5), Tcp(2)]', 'xs[2]', 'use',
                                     'val t = xs.remove(2)  xs.remove(1)  xs.push(t.take())  xs[1].close()', STOP),
    'same_popped_past_columns': (HS + '\n    var cs: [H, layout: soa] = [H(5), H(6)]', 'hs[1].l', 'use',
                                 'val t = hs.pop()  cs.pop()  hs.push(t.take())  hs[1].l.close()', STOP),
    'same_removed_past_columns': (HS + '\n    var cs: [H, layout: soa] = [H(5), H(6)]', 'hs[1].l', 'use',
                                  'val t = hs.pop()  cs.remove(0)  hs.push(t.take())  hs[1].l.close()', STOP),
    'same_popped_past_bounded_lists': (HS + '\n    var bs: [Names; <=3] = [Some(5), Some(6)]', 'hs[1].l', 'use',
                                       'val t = hs.pop()  bs.pop()  hs.push(t.take())  hs[1].l.close()', STOP),
    'same_removed_past_bounded_lists': (HS + '\n    var bs: [Names; <=3] = [Some(5), Some(6)]', 'hs[1].l', 'use',
                                        'val t = hs.pop()  bs.remove(0)  hs.push(t.take())  hs[1].l.close()', STOP),
    # The `drop` block of the value that is replaced hands the object on.
    'same_back_from_drop_block': (KK, 'k', 'use_k', 'k = K(8, false)  k.l = park.take()  k.close()', STOP),
    'same_global_back_from_drop_block': ('gk = K(1, true)', 'gk', 'use_k',
                                         'gk = K(8, false)  gk.l = park.take()  gk.close()', STOP),
    'drop_block_hands_nothing_on': ('var k = K(1, false)', 'k', 'use_k', 'k = K(8, false)  k.close()', RUN),
    # Not needed: nobody knows that what is stored is not what was handed
    # out (`same_holders_stored_by_index`).
    'kept_popped_another_stored': (HS, 'hs[1].l', 'use',
                                   'val t = hs.pop()  hs.push(H(7))  hs[1] = H(8)  hs[1].l.close()', STOP),
}


def nested_cells():
    """What the method of the outer object changes, by where the inner
    implementor lies: in the bytes the callee has a copy of, in a cell, in a
    cell with an object declared `nocopy` in it, an optional that is null and
    one that is not."""
    kinds = {'inline': (0, 'stop', 'stop', 'stop'), 'cell': (1, 'run', 'run', 'run'),
             'cell_nocopy': (2, 'stop', 'run', 'any'), 'null': (10, 'run', 'run', 'run'),
             'optional': (11, 'stop', 'stop', 'stop')}
    for kind, (k, close, count, renew) in kinds.items():
        for place, decl, lent, fn, at in (
                ('value', f'var g = G({k})', 'g.o', 'look', 'g.o'),
                ('holder', f'var g = G({k})', 'g', 'look_g', 'g.o'),
                ('element', f'var gs: [G] = [G({k}), G(1)]', 'gs[0].o', 'look', 'gs[0].o')):
            for what, want in (('oclose', close), ('count', count), ('renew', renew)):
                yield f'nested_{kind}_{place}_{what}', (decl, lent, fn, f'{at}.{what}()', (want,) * 3)


def cases():
    for decls, cells in ((DECLS, CELLS.items()), (DECLS + MORE, MORE_CELLS.items()),
                         (DECLS + MORE, block_cells()), (NESTED, nested_cells())):
        for name, (decl, lent, fn, text, wants) in cells:
            decl = decl.replace('  ', '\n    ')
            for (kind, (field, init, drop)), want in zip(KINDS.items(), wants):
                head = decls.replace('@FIELD@', field).replace('@SET@', init).replace('@DROP@', drop)
                body = ''.join(f'        {s}\n' for s in text.split('  '))
                expect = 'true 2' if lent.endswith(('[1]', '[2]')) or '[1].' in lent else 'true 1'
                yield f'{name}-{kind}', head + f'''func main() {{
    {decl}
    val got = {fn}({lent}, func() {{
{body}    }})
    if got == "{expect}" {{ println("ok") }} else {{ println("WRONG {{got}}") }}
}}
''', want


def run_one(ironc, work, name, src, want):
    path = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True,
                           text=True, timeout=300)
        if b.returncode != 0:
            return name, 'does not build: ' + (b.stdout + b.stderr)[-600:]
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=99', '--leak-check=full',
                            '--errors-for-leak-kinds=definite', exe],
                           capture_output=True, text=True, timeout=300, errors='replace')
    except subprocess.TimeoutExpired:
        return name, 'timed out'
    finally:
        if os.path.exists(exe):
            os.remove(exe)
    err = r.stderr
    if 'Invalid read' in err or 'Invalid write' in err or 'Invalid free' in err or 'uninitialised' in err:
        return name, 'memory error: ' + err[:600]
    stopped = r.returncode in (134, -6) and any(s in err for s in STOPS)
    if want == 'stop' and not stopped:
        return name, f'not stopped (exit {r.returncode}): {r.stdout.strip()} {err[:300]}'
    if want == 'stop' or (want == 'any' and stopped):
        return name, None
    if r.returncode != 0:
        return name, f'stopped or failed (exit {r.returncode}): {err[:300]}'
    if r.stdout.strip().splitlines()[-1:] != ['ok']:
        return name, f'the callee did not read the value as it was: {r.stdout.strip()}'
    return name, None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    ironc, work = sys.argv[1], sys.argv[2]
    jobs, only = 4, None
    args = sys.argv[3:]
    while args:
        a = args.pop(0)
        if a == '-j':
            jobs = int(args.pop(0))
        elif a == '--only':
            only = args.pop(0)
    if not shutil.which('valgrind'):
        print('value_replaced_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    todo = [c for c in cases() if not only or only in c[0]]
    with ThreadPoolExecutor(jobs) as ex:
        failed = [(n, w) for n, w in ex.map(lambda c: run_one(ironc, work, *c), todo) if w]
    for name, why in failed:
        print(f'FAIL {name}: {why}')
    if failed or not todo:
        print(f'value_replaced_matrix FAILED ({len(failed)} of {len(todo)} programs)')
        return 1
    stops = sum(1 for c in todo if c[2] == 'stop')
    print(f'value_replaced_matrix OK ({len(todo)} programs: {stops} stopped)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
