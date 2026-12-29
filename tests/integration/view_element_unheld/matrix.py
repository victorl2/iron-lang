#!/usr/bin/env python3
"""An element reached through a view is kept as one reached by its list (#2998, #2999).

A view carries a buffer and no list. What a build without the checker does for an
element named by its list went by the list, and an element named through a
view got none of it: a pointer to it outlived the call it was lent to with
nothing to stop its next read (#2998), and an operand read through it was
not kept while a later operand ran (#2999). A build without the checker read freed
memory.

Two areas, one program for each combination that makes sense:

  kept     a pointer to the element kept past the call it was lent to:
           `view` (how the element is reached) by `route` (how the pointer
           leaves the call) by `change` (what runs before it is read)
  operand  a value read through the view, used by an operation whose later
           operand changes the list: `view` by `value` (what is read) by
           `op` (what uses it) by `change`

Required of a build without the checker under valgrind, whatever the checker says of
the program: no invalid read, write or free, and an end that is one of
  - `end` printed last and the value the element had (`operand`), or
  - a stop by the runtime with a message (a stale pointer, a pinned list,
    an index out of bounds).
A pointer that is kept always stops, as it does by the name of the list.
An operand under a change that changes nothing always runs to its end.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]... [--stride N]
            [--expect-unkept] [--verdicts]

--expect-unkept is for a compiler from before the fix: failures are
counted and printed, and at least one is required.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape {
    readonly func label(k: Int) -> String
}
object Circle impl Shape {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func label(k: Int) -> String { return "{self.tag} {k}" }
}
object Wide impl Shape {
    var tag: String
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var words: [String]
    init(i: Int) {
        self.tag = name(i)
        self.a = i
        self.b = i
        self.c = i
        self.d = i
        self.e = i
        self.f = i
        self.words = [name(i)]
    }
    readonly func label(k: Int) -> String { return "{self.tag} {self.words[0]} {k}" }
}
object Cell {
    var s: String
    init(i: Int) { self.s = name(i) }
    readonly func label(k: Int) -> String { return "{self.s} {k}" }
}
enum Tag { Empty, Named(String) }
object El {
    var note: String
    var shape: Shape
    var wide: Shape
    var maybe: Shape?
    var opt: String?
    var hand: shared Cell
    var cell: Cell
    var words: [String]
    var fixed: [String; 2]
    var nums: [Int; 3]
    var cells: [Cell; 2]
    var shapes: [Shape; 2]
    var bound: [String; <=3]
    var tag: Tag
    init(i: Int) {
        self.note = name(i)
        self.shape = Circle(i)
        self.wide = Wide(i)
        self.maybe = Circle(i)
        self.opt = name(i)
        self.hand = shared Cell(i)
        self.cell = Cell(i)
        self.words = [name(i), name(i)]
        self.fixed = [name(i), name(i)]
        self.nums = [i, i, i]
        self.cells = [Cell(i), Cell(i)]
        self.shapes = [Circle(i), Wide(i)]
        self.bound = [name(i), name(i)]
        self.tag = Tag.Named(name(i))
    }
    func me() -> *El { return self }
}
object Keeper {
    var p: *El
    init(p: *El) { self.p = p }
}
func first(p: *El) -> *El { return p }
func maybe(p: ?*El) -> ?*El { return p }
func field(p: *String) -> *String { return p }
func result(p: *El) -> Result[*El, String] { return Result.Ok(p) }
func through(var e: El) -> *El { return e }
func two(p: *El, n: Int) { println(p.note.upper()) }
func grow(var l: [El]) -> Int {
    for i in range(40) { l.push(El(i + 50)) }
    return 1
}
func clr(var l: [El]) -> Int {
    l.clear()
    val a = El(60)
    val b = El(61)
    return 1
}
func repl(var l: [El]) -> Int {
    l[1] = El(70)
    return 1
}
func parts(var l: [El]) -> Int {
    l[1].note = name(71)
    l[1].shape = Circle(71)
    l[1].wide = Wide(71)
    l[1].maybe = null
    l[1].opt = null
    l[1].hand = shared Cell(71)
    l[1].cell = Cell(71)
    l[1].fixed = [name(71), name(71)]
    l[1].nums = [71, 71, 71]
    l[1].cells = [Cell(71), Cell(71)]
    l[1].shapes = [Circle(71), Wide(71)]
    l[1].bound = [name(71), name(71)]
    l[1].tag = Tag.Empty
    return 1
}
func whole(var l: [El]) -> Int {
    l = [El(80), El(81)]
    return 1
}
func none(var l: [El]) -> Int { return 1 }
func ident(n: Int) -> Int { return n }
func showt(t: Tag, n: Int) -> String {
    match t {
        Tag.Empty -> { return "empty" }
        Tag.Named(s) -> { return "{s} {n}" }
    }
}
func shows(s: Shape, n: Int) -> String { return s.label(n) }
func showc(c: Cell, n: Int) -> String { return c.label(n) }
func showm(s: Shape?, n: Int) -> String {
    if s != null { return s.label(n) }
    return "null"
}
func showo(s: String?, n: Int) -> String {
    if s != null { return "{s} {n}" }
    return "null"
}
func showw(w: [String], n: Int) -> String { return "{w[0]} {n}" }
func showf(w: [String; 2], n: Int) -> String { return "{w[0]} {n}" }
func showss(w: [Shape; 2], n: Int) -> String { return "{w[1].label(n)}" }
func ptrc(p: *Cell) -> String { return p.label(4) }
func showtext(s: String, n: Int) -> String { return "{s} {n}" }
'''

# view: how the element 1 of `ys` is reached -> (lines before, the element)
VIEWS = {
    'list': ('', 'ys[1]'),                          # by its name: the pattern
    'val': ('    val v = ys.view()\n', 'v[1]'),
    'slice': ('    val v = ys.view().slice(1, 2)\n', 'v[0]'),
    'mut': ('    var v = ys.view_mut()\n', 'v[1]'),
    'noname': ('', 'ys.view()[1]'),
}
CHANGES = ['none', 'other', 'grow', 'clr', 'repl', 'parts', 'whole', 'fngrow', 'fnclr']

# route -> (lines that make the pointer, lines that read it, a writable view only)
ROUTES = {
    'val': ('    val q = first(@)\n    CHG\n    two(q, 1)\n', False),
    'opt': ('    val q = maybe(@)\n    CHG\n    if q != null { two(q, 1) }\n', False),
    'field': ('    val q = field(@.note)\n    CHG\n    println(q.upper())\n', False),
    'keeper': ('    val k = Keeper(@)\n    CHG\n    two(k.p, 1)\n', False),
    'match': ('    val k = ident(1)\n    two(match k {\n        1 -> first(@)\n'
              '        else -> first(@)\n    }, CHG)\n', False),
    'try': ('    two(try result(@), CHG)\n', False),
    'result': ('    val r = result(@)\n    CHG\n    two(r.expect("x"), 1)\n', False),
    'me': ('    val q = @.me()\n    CHG\n    two(q, 1)\n', True),
    'varparam': ('    val q = through(@)\n    CHG\n    two(q, 1)\n', True),
    'lambda': ('    val f = func(p: *El) -> *El { return p }\n    val q = f(@)\n    CHG\n'
               '    two(q, 1)\n', False),
    'funcvalue': ('    val fs: [func(*El) -> *El] = [first]\n    val q = fs[0](@)\n    CHG\n'
                  '    two(q, 1)\n', False),
}

# value -> (path from the element, {op: expression with @ and N})
VALUES = {
    'string': ('note', {'arg': 'showtext(@, N)', 'interp': '"{@} {N}"', 'plus': '@ + "{N}"'}),
    'iface': ('shape', {'arg': 'shows(@, N)', 'recv': '@.label(N)'}),
    'wide': ('wide', {'arg': 'shows(@, N)', 'recv': '@.label(N)'}),
    'optiface': ('maybe', {'arg': 'showm(@, N)'}),
    'optstring': ('opt', {'arg': 'showo(@, N)'}),
    'shared': ('hand', {'recv': '@.label(N)'}),
    'object': ('cell', {'arg': 'showc(@, N)', 'recv': '@.label(N)'}),
    'list': ('words', {'arg': 'showw(@, N)', 'index': '@[N]', 'get': '@.get(N)'}),
    'fixed': ('fixed', {'arg': 'showf(@, N)', 'slice': '@[0..N][0]', 'index': '@[N]', 'get': '@.get(N)'}),
    'nums': ('nums', {'index': '"{@[N]} long enough"'}),
    'cells': ('cells', {'index': '@[N].s', 'ptr': 'ptrc(@[N])', 'recv': '@[N].label(4)'}),
    'shapes': ('shapes', {'arg': 'showss(@, N)', 'index': '@[N].label(3)'}),
    'bound': ('bound', {'index': '@[N]', 'get': '@.get(N)'}),
    'enum': ('tag', {'arg': 'showt(@, N)'}),
}


def change_expr(change):
    return {'fngrow': 'g()', 'fnclr': 'g()', 'other': 'grow(zs)'}.get(change, '%s(ys)' % change)


def program(cell):
    area, view, *rest = cell
    before, elem = VIEWS[view]
    change = rest[-1]
    chg = change_expr(change)
    if area == 'kept':
        body, writable = ROUTES[rest[0]]
        if view == 'noname' and rest[0] not in ('me',):
            return None         # E0270: the address of an element of a view with no name
        if writable and view in ('val', 'slice', 'noname'):
            return None
        if change in ('fngrow', 'fnclr'):
            return None
        body = body.replace('@', elem).replace('CHG', chg)
    else:
        if view == 'noname' and rest[1] == 'ptr':
            return None         # E0270, as above
        path, ops = VALUES[rest[0]]
        expr = ops[rest[1]].replace('@', '%s.%s' % (elem, path)).replace('N', chg)
        body = '    println(%s)\n' % expr
    sig = 'func run(var ys: [El], var zs: [El]) -> Result[Int, String] {\n'
    if change in ('fngrow', 'fnclr'):
        # by a function value over a global list
        fn = {'fngrow': 'grow', 'fnclr': 'clr'}[change]
        return (HEAD + 'var ys: [El] = [El(1), El(2)]\nfunc work(g: func() -> Int) {\n'
                + before + body + '}\nfunc main() {\n    work(func() -> Int { return %s(ys) })\n'
                '    println("end")\n}\n' % fn)
    return (HEAD + sig + before + body + '    return Result.Ok(1)\n}\nfunc main() {\n'
            '    var ys: [El] = [El(1), El(2)]\n    var zs: [El] = [El(3)]\n    val r = run(ys, zs)\n    println("end")\n}\n')


def matrix():
    cells = []
    for view in VIEWS:
        for change in CHANGES:
            for route in ROUTES:
                cells.append(('kept', view, route, change))
            for value, (_, ops) in VALUES.items():
                for op in ops:
                    cells.append(('operand', view, value, op, change))
    return [c for c in cells if program(c) is not None]


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


STOPS = ('stale pointer dereference', 'access out of bounds', 'while a pointer to one of its elements is in use',
         'index out of bounds', 'list changed while', 'while a call')


def one(args):
    ironc, work, cell, valgrind = args
    name = '-'.join(cell)
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(cell))
    rc, o, e = run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], d)
    if rc != 0:
        codes = ','.join(sorted(set(re.findall(r'error\[(E\d+)\]', o + e))))
        end = 'rejected ' + codes if codes else 'no-build: ' + (o + e).strip()[-300:]
    else:
        rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './p'], d)
        if re.search(r'Invalid (read|write|free)|uninitialised', e):
            end = 'invalid'
        elif rc == 0 and o.rstrip().endswith('end'):
            end = 'ran: ' + o.split('\n')[0][:60]
        elif rc != -99 and any(s in e for s in STOPS):
            end = 'stopped'
        else:
            end = 'rc=%d: %s' % (rc, (e.strip() or o.strip())[:200])
    shutil.rmtree(d, ignore_errors=True)
    change = cell[-1]
    ok = end == 'stopped' or end.startswith('ran: ')
    if cell[0] == 'kept':
        # (E0377 on every build: the change is under the outer call.)
        ok = end == 'stopped' or end == 'rejected E0377'
    elif change in ('none', 'other'):
        ok = end.startswith('ran: ') and ('2' in end)
    elif end.startswith('rejected E0377'):
        ok = True
    return name, ok, end


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, [], 1
    listing = expect = verdicts = False
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--only':
            only.append(argv[i + 1]); i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-unkept':
            expect = True
        elif a == '--verdicts':
            verdicts = True
        else:
            pos.append(a)
        i += 1
    cells = [c for c in matrix() if all(o in '-'.join(c) for o in only)][::stride]
    if listing:
        for c in cells:
            print('-'.join(c))
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('view_element_unheld_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    bad = 0
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for name, ok, end in ex.map(one, [(ironc, work, c, valgrind) for c in cells]):
            if verdicts:
                print('%-44s %s' % (name, end), flush=True)
            if not ok:
                bad += 1
                print('%s %s: %s' % ('unkept' if expect else 'FAIL', name, end), flush=True)
    print('%d programs, %d failed' % (len(cells), bad))
    if expect:
        return 0 if bad else 1
    if bad:
        return 1
    print('view_element_unheld_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
