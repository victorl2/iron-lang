#!/usr/bin/env python3
"""A call is lent an interface value whose implementor is or holds an object
declared `nocopy`, and reads a copy of its bytes. While the call runs the
object is handed out of the place the caller keeps it in (`pop()`,
`remove(i)`, `take()`, a `drop` block that hands it on) and goes on somewhere
else (#4254). Built with the checker off; a program has many cells and runs one.

    handed_out_matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING]

`stop`: the object is changed where it is by then, and the callee would read
it as it was, so the program must stop. `run`: it is kept, moved on, replaced
or thrown away unchanged, or another object is changed; the program ends
normally and the callee has read the value as it was at the call. `any`: an
object that cannot be told from the one handed out is changed; a stop that is
not needed is allowed there. An object that owns memory or has a `drop` block
may stop where it leaves its place, also in a `run` cell.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from value_replaced_matrix import DECLS, KINDS, STOPS  # noqa: E402

MORE = '''interface Names { readonly func count() -> Int }
object Count impl Link {
    var c: Conn
    var n: Int
    init(i: Int) { self.c = Conn(i)  self.n = i }
    readonly func usable() -> Bool { return self.c.usable() }
    readonly func num() -> Int { return self.n }
    func close() { self.n = 99 }
}
object Mid {
    var c: Conn
    var k: Int
    init(i: Int) { self.c = Conn(i)  self.k = i }
    func bump() { self.k = 99 }
}
object Deep impl Link {
    var m: Mid
    init(i: Int) { self.m = Mid(i) }
    readonly func usable() -> Bool { return self.m.c.usable() }
    readonly func num() -> Int { return self.m.k }
    func close() { self.m.bump() }
}
object Direct impl Link {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func usable() -> Bool { return self.c.open }
    readonly func num() -> Int { return self.c.id }
    func close() { self.c.open = false }
}
object Maybe impl Link {
    var p: Int
    var m: Tcp?
    init(i: Int) { self.p = i  self.m = Tcp(i) }
    readonly func usable() -> Bool {
        if self.m == null { return false }
        return self.m.usable()
    }
    readonly func num() -> Int { return self.p }
    func close() { if self.m != null { self.m.close() } }
}
nocopy object Own impl Link {
    var open: Bool
    var id: Int
    init(i: Int) { self.open = true  self.id = i }
    readonly func usable() -> Bool { return self.open }
    readonly func num() -> Int { return self.id }
    func close() { self.open = false }
}
enum St {
    Open(Int),
    Closed,
}
nocopy object State impl Link {
    var st: St
    init(i: Int) { self.st = St.Open(i) }
    readonly func usable() -> Bool { match self.st { St.Open(n) -> { return true }\n St.Closed -> { return false } } }
    readonly func num() -> Int { match self.st { St.Open(n) -> { return n }\n St.Closed -> { return 0 } } }
    func close() { self.st = St.Closed }
}
object Wrap impl Link {
    var p: Int
    var l: [Inner; <=2]
    var o: Inner?
    init(i: Int) { self.p = 0  self.l = [In(i)]  self.o = null }
    readonly func usable() -> Bool { return self.l[0].open() }
    readonly func num() -> Int { return self.l[0].id() }
    func close() { self.l[0].shut() }
}
interface Inner {
    readonly func id() -> Int
    readonly func open() -> Bool
    func shut()
}
object In impl Inner {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func id() -> Int { return self.c.id }
    readonly func open() -> Bool { return self.c.open }
    func shut() { self.c.close() }
}
nocopy object Gate {
    var open: Bool
    var id: Int
@FIELD@    init(i: Int) { self.open = true  self.id = i@SET@ }
    func shut() { self.open = false }
}
object T {
    var l: Link?
    var b: [Link; <=3]
    init(i: Int) { self.l = @T@(i)  self.b = [@T@(i)] }
}
func use_t(var t: T, f: func() -> Void) -> String {
    if t.l != null { return use(t.l, f) }
    return "null"
}
func again(l: Link, f: func() -> Void) -> String { return use(l, f) }
func shut(var l: Link) { l.close() }
func keep(l: Link) { }
object HD {
    var l: Link
    init(i: Int) { self.l = @T@(i) }
    drop { self.l.close() }
}
var gt: T = T(0)
var parks: [Link; <=4] = []
object V {
    var v: [Link; <=3]
    var how: Int
    init(how: Int) { self.v = []  self.how = how }
    drop {
        if self.how == 2 { self.v.reverse() }
        if self.how > 0 { parks.push(self.v.pop()) }
    }
}
'''

TYPES = ('Tcp', 'Count', 'Deep', 'Direct', 'Maybe', 'Own', 'State', 'Wrap')

# How the object leaves its place: the declaration, the lent place, the
# function, the expression that hands it out (an interface value, or a holder
# `H` with one in `l`).
OUT = {
    'list_pop': ('var xs: [Link] = [@T@(1), @T@(2)]', 'xs[1]', 'use', 'xs.pop()', ''),
    'list_remove': ('var xs: [Link] = [@T@(1), @T@(2)]', 'xs[0]', 'use', 'xs.remove(0)', ''),
    'holder_pop': ('var hs: [H] = [H(1), H(2)]  hs[1].l = @T@(2)', 'hs[1].l', 'use', 'hs.pop()', '.l'),
    'holder_remove': ('var hs: [H] = [H(1), H(2)]  hs[0].l = @T@(1)', 'hs[0].l', 'use', 'hs.remove(0)', '.l'),
    'bounded_pop': ('var bv: [Link; <=4] = [@T@(1), @T@(2)]', 'bv[1]', 'use', 'bv.pop()', ''),
    'bounded_remove': ('var bv: [Link; <=4] = [@T@(1), @T@(2)]', 'bv[0]', 'use', 'bv.remove(0)', ''),
    'bounded_holder_pop': ('var bv: [H; <=4] = [H(1), H(2)]  bv[1].l = @T@(2)', 'bv[1].l', 'use', 'bv.pop()', '.l'),
    'bounded_holder_remove': ('var bv: [H; <=4] = [H(1), H(2)]  bv[0].l = @T@(1)', 'bv[0].l', 'use',
                              'bv.remove(0)', '.l'),
    'global_bounded_pop': ('gt = T(1)', 'gt.b[0]', 'use', 'gt.b.pop()', ''),
    'lent_on': ('var hs: [H] = [H(1), H(2)]  hs[1].l = @T@(2)', 'hs[1].l', 'again', 'hs.pop()', '.l'),
}

# Where it goes. @OUT@ is that expression, @L@ the way from it to the
# interface value, @E@ the type of a list of it.
GOES = {
    'local': ('var t = @OUT@  t@L@.close()', 'stop'),
    'moved_local': ('val t = @OUT@  var u = t.take()  u@L@.close()', 'stop'),
    'another_list': ('var ys: [@E@] = []  ys.push(@OUT@)  ys[0]@L@.close()', 'stop'),
    'another_vector': ('var ys: [@E@; <=2] = []  ys.push(@OUT@)  ys[0]@L@.close()', 'stop'),
    'a_handle': ('val s: shared @E@ = shared @OUT@  s@L@.close()', 'stop'),
    'by_parameter': ('var t = @OUT@  shut(t@L@)', 'stop'),
    'lent_again': ('var t = @OUT@  val q = use(t@L@, func() { t@L@.close() })  println(q)', 'stop'),
    'by_task': ('var t = @OUT@  val w = spawn("w") { t@L@.close() }  await w', 'stop'),
    'kept': ('val t = @OUT@  println("{t@L@.num()}")', 'run'),
    'kept_lent': ('val t = @OUT@  val q = use(t@L@, func() { })  println(q)', 'run'),
    'pushed_kept': ('var ys: [@E@] = []  ys.push(@OUT@)', 'run'),
    'pushed_replaced': ('var ys: [@E@] = []  ys.push(@OUT@)  ys[0] = @N@(8)  ys[0]@L@.close()', 'run'),
    'kept_another_changed': ('val t = @OUT@  var n = @N@(8)  n@L@.close()', 'run'),
    'discarded_alike_changed': ('@OUT@  var n = @N@(@I@)  n@L@.close()', 'run'),
    'kept_another_alike_type': ('val t = @OUT@  var n = @T@(8)  n.close()  println("{t@L@.num()}")', 'run'),
    'kept_another_type': ('val t = @OUT@  var g = Gate(@I@)  g.shut()', 'run'),
    'kept_alike_changed': ('val t = @OUT@  var n = @N@(@I@)  n@L@.close()', 'any'),
}

HS = 'var hs: [H] = [H(1), H(2)]'
X = 'var xs: [Link] = [Tcp(1), Tcp(2)]'
VS = 'var ks: [V] = [V(0), V(@)]  ks[1].v.push(Tcp(1))  ks[1].v.push(Tcp(2))'
# name: declaration, lent place, function, statements, verdict.
CELLS = {
    # The programs of the issue.
    'issue_popped': (HS, 'hs[1].l', 'use', 'var t = hs.pop()  t.l.close()', 'stop'),
    'issue_back_after_a_shift': (HS, 'hs[0].l', 'use',
                                 'val t = hs.remove(0)  hs.insert(0, t.take())  hs[0].l.close()', 'stop'),
    'issue_back_from_a_drop_block': (VS.replace('@', '1'), 'ks[1].v[1]', 'use',
                                     'ks[1] = V(0)  ks[1].v.push(Tcp(7))  ks[1].v.push(parks.pop())  '
                                     'ks[1].v[1].close()', 'stop'),
    # The `drop` block hands the object on and it is changed elsewhere.
    'block_hands_on': (VS.replace('@', '1'), 'ks[1].v[1]', 'use', 'ks[1] = V(0)  parks[0].close()', 'stop'),
    'block_moves_hands_on': (VS.replace('@', '2'), 'ks[1].v[0]', 'use', 'ks[1] = V(0)  parks[0].close()', 'stop'),
    'block_hands_another_on': (VS.replace('@', '1'), 'ks[1].v[0]', 'use', 'ks[1] = V(0)  parks[0].close()', 'run'),
    'block_hands_on_kept': (VS.replace('@', '1'), 'ks[1].v[1]', 'use',
                            'ks[1] = V(0)  ks[1].v.push(Tcp(7))  ks[1].v[0].close()', 'run'),
    'removed_block_hands_on': (VS.replace('@', '1'), 'ks[1].v[1]', 'use', 'ks.pop()  parks[0].close()', 'stop'),
    # The `drop` block of the holder changes the object.
    'block_changes_discarded': ('var ds: [HD] = [HD(1), HD(2)]', 'ds[1].l', 'use', 'ds.pop()', 'stop'),
    'block_changes_replaced': ('var ds: [HD] = [HD(1), HD(2)]', 'ds[1].l', 'use', 'ds[1] = HD(8)', 'stop'),
    'optional_taken': ('gt = T(1)', 'gt', 'use_t', 'var t = gt.l.take()  if t != null { t.close() }', 'stop'),
    'optional_taken_kept': ('gt = T(1)', 'gt', 'use_t', 'val t = gt.l.take()', 'run'),
    'all_closed': (HS, 'hs[0].l', 'use', 'while hs.len() > 0 { var t = hs.pop()  t.l.close() }', 'stop'),
    'others_closed': (HS, 'hs[0].l', 'use', 'while hs.len() > 1 { var t = hs.pop()  t.l.close() }', 'run'),
    'moved_twice': (X, 'xs[1]', 'use', 'xs.insert(0, xs.pop())  xs.push(xs.remove(0))  xs[1].close()', 'stop'),
    'stored_then_popped_again': (X, 'xs[1]', 'use',
                                 'xs.push(xs.pop())  var t = xs.pop()  t.close()', 'stop'),
    'kept_place_filled': (HS, 'hs[1].l', 'use', 'val t = hs.pop()  hs.push(H(8))  hs[1].l.close()', 'run'),
    'kept_place_assigned': (HS, 'hs[1].l', 'use',
                            'val t = hs.pop()  hs.push(H(7))  hs[1] = H(8)  hs[1].l.close()', 'run'),
    'kept_neighbour_changed': (HS, 'hs[1].l', 'use', 'val t = hs.pop()  hs[0].l.close()', 'run'),
    'eaten': (X, 'xs[1]', 'use', 'keep(xs.pop())  xs[0].close()', 'run'),
    'two_calls_inner': (HS, 'hs[1].l', 'use',
                        'val q = use(hs[0].l, func() { var t = hs.pop()  t.l.close() })', 'stop'),
    'after_the_call': (HS, 'hs[0].l', 'use',
                       'val q = use(hs[1].l, func() { })  println(q)  var t = hs.pop()  t.l.close()', 'run'),
}


def cell(number, decl, lent, fn, text):
    text = text.replace('{ var t = hs.pop()  t.l.close() }', '{\n var t = hs.pop()\n t.l.close()\n }')
    body = ''.join(f'        {s}\n' for s in text.split('  '))
    expect = 'true 2' if lent.endswith('[1]') or '[1].l' in lent or lent.endswith('.v[1]') else 'true 1'
    decl = decl.replace('  ', '\n    ')
    return f'''func cell_{number}() {{
    {decl}
    val got = {fn}({lent}, func() {{
{body}    }})
    if got == "{expect}" {{ println("ok") }} else {{ println("WRONG {{got}}") }}
}}
'''


def cases():
    """(implementor, kind), name, the parts of the cell, verdict."""
    for name, (decl, lent, fn, text, want) in CELLS.items():
        for kind in KINDS:
            yield ('Tcp', kind), f'{name}-{kind}', (decl, lent, fn, text), want
    for o, (decl, lent, fn, out, way) in OUT.items():
        for g, (text, want) in GOES.items():
            for t in TYPES:
                # (`H(8)` holds a Tcp: another object, whatever `t` is)
                s = (text.replace('@OUT@', out).replace('@L@', way).replace('@E@', 'H' if way else 'Link')
                     .replace('@T@', t).replace('@N@', 'H' if way else t).replace('@I@', '2' if '[1]' in lent else '1'))
                yield (t, 'plain'), f'{o}-{g}-{t}', (decl.replace('@T@', t), lent, fn, s), want


CELLS_OF_A_PROGRAM = 48


def programs(only):
    """The cells that share their declarations go into one program, which runs
    the one whose number it reads."""
    groups = {}
    for key, name, parts, want in cases():
        if not only or only in name:
            groups.setdefault(key, []).append((name, parts, want))
    for (t, kind), todo in groups.items():
        field, init, drop = KINDS[kind]
        head = (DECLS + MORE.replace('@T@', t)).replace('@FIELD@', field).replace('@SET@', init)
        head = head.replace('@DROP@', drop)
        for at in range(0, len(todo), CELLS_OF_A_PROGRAM):
            some = todo[at:at + CELLS_OF_A_PROGRAM]
            src = head + ''.join(cell(n, *parts) for n, (_, parts, _) in enumerate(some))
            src += 'func main() {\n    val line = IO.read_line()\n    if line == null { return }\n'
            src += ''.join(f'    if line == "{n}" {{ cell_{n}() }}\n' for n in range(len(some))) + '}\n'
            yield f'{t}_{kind}_{at}', src, kind, [(name, want) for name, _, want in some]


def verdict(exe, number, want, kind):
    try:
        r = subprocess.run([exe], input=f'{number}\n', capture_output=True, text=True, timeout=300, errors='replace')
    except subprocess.TimeoutExpired:
        return 'timed out'
    stopped = r.returncode in (134, -6, 0xC0000409) and any(s in r.stderr for s in STOPS)
    if want == 'stop':
        return None if stopped else f'not stopped (exit {r.returncode}): {r.stdout.strip()} {r.stderr[:300]}'
    if stopped and (want == 'any' or kind != 'plain'):
        return None
    if r.returncode != 0:
        return f'stopped or failed (exit {r.returncode}): {r.stderr[:300]}'
    if r.stdout.strip().splitlines()[-1:] != ['ok']:
        return f'the callee did not read the value as it was: {r.stdout.strip()}'
    return None


def run_program(ironc, work, name, src, kind, cells_of):
    path, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write('import io\n' + src)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], capture_output=True,
                       text=True, timeout=600)
    if b.returncode != 0:
        return [(n, 'does not build: ' + b.stderr[:900] if i == 0 else 'does not build') for i, (n, _) in enumerate(cells_of)]
    return [(n, verdict(exe, i, want, kind)) for i, (n, want) in enumerate(cells_of)]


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
    os.makedirs(work, exist_ok=True)
    todo = list(programs(only))
    with ThreadPoolExecutor(jobs) as ex:
        done = [c for p in ex.map(lambda p: run_program(ironc, work, *p), todo) for c in p]
    failed = [(n, why) for n, why in done if why]
    for name, why in failed:
        print(f'FAIL {name}: {why}')
    if failed or not done:
        print(f'handed_out_matrix FAILED ({len(failed)} of {len(done)} cells)')
        return 1
    stops = sum(1 for p in todo for c in p[3] if c[1] == 'stop')
    print(f'handed_out_matrix OK ({len(done)} cells: {stops} stopped)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
