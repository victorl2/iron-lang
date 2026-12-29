#!/usr/bin/env python3
"""The C types of a program are declared in an order that follows what each
field needs (#1668, #1816, #2312, #2401, #2613, #2868, #3032).

A field needs one of three things of the type it names: the complete struct
(it is held inline), only a name (it is behind a pointer), or functions that
can come later (a table, a list of optionals, a lock, a Box). A cell here is one
program that `ironc check` accepts and that must build, run and print `ok`:

  holder  what has the field: obj (an object), enu (an enum's payload), gen
          (an instance of a generic object), genenu (of a generic enum),
          impl (an implementor of the interface), held (an object that an
          implementor of the interface holds)
  route   how the field reaches the element, see ROUTES
  elem    obj, enu (an enum with a payload), iface (an interface value),
          key (an object that is a key of a Map or a Set), self (the holder
          itself), mobj, menu, miface (an object, an enum, an implementor
          that hold the holder inline), back (an object that holds it in a
          Box)

A recursive element is left out where the type would contain itself.

Usage: type_order_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--stride N]
       [--keep DIR] [--valgrind]
--stride N: every Nth cell.
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

HOLDERS = {
    'obj': 'object H {{\n    val x: {T}\n    val n: Int\n}}\n',
    'enu': 'enum H {{ Nil, Has({T}) }}\n',
    'gen': 'object H[U] {{\n    val x: {T}\n    val n: U\n}}\n',
    'genenu': 'enum H[U] {{ Nil, Has({T}), Other(U) }}\n',
    'impl': 'object H impl Show {{\n    val x: {T}\n    val n: Int\n'
            '    readonly func show() -> Int {{ return self.n }}\n}}\n',
    'held': 'object H {{\n    val x: {T}\n    val n: Int\n}}\n'
            'object Q impl Show {{\n    val h: H\n'
            '    readonly func show() -> Int {{ return 7 }}\n}}\n',
}

# The type of the field; what makes the empty value (or None when there is
# none: the value is then the full one); the statements that fill `m` with
# the element V; whether the element is inline; whether the value can be
# copied.
ROUTES = {
    'plain': ('{E}', None, 'return {V}', True, True),
    'opt': ('{E}?', 'null', 'return {V}', True, True),
    'tuple': ('({E}, Int)', None, 'return ({V}, 1)', True, True),
    'vec': ('[{E}; <=2]', '[]', 'm.push({V})', True, True),
    'list': ('[{E}]', '[]', 'm.push({V})', False, True),
    'listlist': ('[[{E}]]', '[]', 'var i: [{E}] = []\n    i.push({V})\n    m.push(i.take())',
                 False, True),
    'optlist': ('[{E}]?', 'null', 'var i: [{E}] = []\n    i.push({V})\n    return i.take()',
                False, True),
    'optlistlist': ('[[{E}]]?', 'null', 'var i: [[{E}]] = []\n    return i.take()', False, True),
    'listopt': ('[{E}?]', '[]', 'm.push({V})', False, True),
    'listvec': ('[[{E}; <=2]]', '[]', 'm.push([{V}])', False, True),
    'map': ('Map[Int, {E}]', 'Map[Int, {E}]()', 'm.put(1, {V})', False, True),
    'mapopt': ('Map[Int, {E}?]', 'Map[Int, {E}?]()', 'm.put(1, {V})', False, True),
    'maplist': ('Map[Int, [{E}]]', 'Map[Int, [{E}]]()',
                'var i: [{E}] = []\n    i.push({V})\n    m.put(1, i.take())', False, True),
    'mapoptlist': ('Map[Int, [{E}]?]', 'Map[Int, [{E}]?]()',
                   'var i: [{E}] = []\n    i.push({V})\n    m.put(1, i.take())', False, True),
    'maptuple': ('Map[Int, (Int, {E})]', 'Map[Int, (Int, {E})]()', 'm.put(1, (1, {V}))',
                 False, True),
    'maptuplist': ('Map[Int, (Int, [{E}])]', 'Map[Int, (Int, [{E}])]()',
                   'var i: [{E}] = []\n    i.push({V})\n    m.put(1, (1, i.take()))',
                   False, True),
    'mapmap': ('Map[Int, Map[Int, {E}]]', 'Map[Int, Map[Int, {E}]]()',
               'var i = Map[Int, {E}]()\n    i.put(1, {V})\n    m.put(1, i.take())', False, True),
    'listmap': ('[Map[Int, {E}]]', '[]',
                'var i = Map[Int, {E}]()\n    i.put(1, {V})\n    m.push(i.take())', False, True),
    'set': ('Set[{E}]', 'Set[{E}]()', 'm.add({V})', False, True),
    'mapkey': ('Map[{E}, Int]', 'Map[{E}, Int]()', 'm.put({V}, 1)', False, True),
    'rwlock': ('RWLock[{E}]', None, 'return RWLock({V})', False, False),
    'rwopt': ('RWLock[{E}?]', 'RWLock[{E}?](null)', 'return RWLock[{E}?]({V})', False, False),
    'rwlist': ('RWLock[[{E}]]', 'RWLock[[{E}]]([])',
               'var i: [{E}] = []\n    i.push({V})\n    return RWLock[[{E}]](i.take())',
               False, False),
    'mutex': ('Mutex[{E}?]', 'Mutex[{E}?](null)', 'return Mutex[{E}?]({V})', False, False),
    'box': ('Box[{E}]', 'Box.null()', 'return Box[{E}]({V})', False, False),
    'boxopt': ('Box[{E}?]', 'Box.null()', 'return Box[{E}?]({V})', False, False),
    'boxlist': ('Box[[{E}]]', 'Box.null()',
                'var i: [{E}] = []\n    i.push({V})\n    return Box[[{E}]](i.take())', False, False),
    'boxtuple': ('Box[(Int, {E})]', 'Box.null()', 'return Box[(Int, {E})]((1, {V}))', False, False),
    'optbox': ('Box[{E}]?', 'null', 'return Box[{E}]({V})', False, False),
    'listbox': ('[Box[{E}]]', '[]', 'm.push(Box[{E}]({V}))', False, False),
    'mapbox': ('Map[Int, Box[{E}]]', 'Map[Int, Box[{E}]]()', 'm.put(1, Box[{E}]({V}))', False, False),
    'channel': ('Channel[{E}]', 'Channel[{E}](1)', 'return Channel[{E}](2)', False, False),
}

ELEMS = {
    'obj': ('D', 'object D {\n    val s: String\n}\n', 'D("leaf {d}, long enough for the heap")'),
    'enu': ('E', 'enum E { A(Int), B(String) }\n', 'E.B("leaf {d}, long enough for the heap")'),
    'iface': ('Show', '', 'Loud("leaf {d}, long enough for the heap")'),
    'key': ('K', 'object K impl Hashable {\n    val s: String\n'
                 '    pure func hash() -> Int { return self.s.len() }\n'
                 '    pure func equals(other: Hashable) -> Bool {\n'
                 '        if other is K { return self.s == other.s }\n        return false\n    }\n}\n',
            'K("leaf {d}, long enough for the heap")'),
    'self': ('{H}', '', '{W}'),
    'mobj': ('N', 'object N {{\n    val h: {G}\n    val k: Int\n}}\n', 'N({W}, 1)'),
    'menu': ('M', 'enum M {{ Leaf(Int), Node({G}) }}\n', 'M.Node({W})'),
    'miface': ('Show', 'object P impl Show {{\n    val h: {G}\n'
                       '    readonly func show() -> Int {{ return 5 }}\n}}\n', 'P({W})'),
    # An object that holds the holder in a box, whose own glue asks for the
    # glue of the holder and the other way round (box routes only).
    'back': ('C', 'object C {{\n    var h: Box[{G}]\n    var s: String\n    init(d: Int) {{\n'
                  '        self.h = Box.null()\n        if d > 1 {{ self.h = Box({W}) }}\n'
                  '        self.s = "back {{d}}, long enough for the heap"\n    }}\n}}\n', 'C(d)'),
}
RECURSIVE = ('self', 'mobj', 'menu', 'miface', 'back')

PRELUDE = '''interface Show {
    readonly func show() -> Int
}
object Loud impl Show {
    val s: String
    readonly func show() -> Int { return self.s.len() }
}
'''

# The programs of the issues, and what each prints.
ISSUES = {
    '1668': ('1\n', PRELUDE + '''object Shelf {
    val rows: Map[String, [Show]]
}
func main() {
    var m = Map[String, [Show]]()
    m.put("a", [Loud("x")])
    val s = Shelf(m.take())
    println("{s.rows.get("a").len()}")
}
'''),
    '1816': ('ok\n', '''interface J {
    func j() -> Int
}
object W {
    val g: [[J]]?
}
func main() {
    val w = W(null)
    println("ok")
}
'''),
    '2312': ('1\n', '''enum Item { Leaf(Int), Group(Node) }
object Node {
    var items: [Item]
    init() { self.items = [] }
}
func main() {
    var n = Node()
    n.items.push(Item.Leaf(1))
    println("{n.items.len()}")
}
'''),
    '2312-iface': ('0\n', '''enum Tree { Nil, F(Face) }
interface Face { readonly func size() -> Int }
object Small impl Face {
    var tr: [Tree]
    init() { self.tr = [] }
    readonly func size() -> Int { return self.tr.len() }
}
func main() {
    val t = Tree.F(Small())
    match t {
        Tree.F(f) -> { println("{f.size()}") }
        else -> {}
    }
}
'''),
    '2401': ('ok\n', '''enum Kind { Plain, Named(String) }
object Holder {
    var l: RWLock[Kind]
    init() { self.l = RWLock(Kind.Named("a name")) }
}
func main() {
    val h = Holder()
    println("ok")
}
'''),
    '2613': ('1\n', '''object Node {
    val kids: Map[Int, Node]
    val name: String
}
func main() {
    var none: Map[Int, Node] = Map()
    var m: Map[Int, Node] = Map()
    m.put(1, Node(none.take(), "leaf node, long enough for the heap"))
    val root = Node(m.take(), "root node, long enough for the heap")
    println("{root.kids.len()}")
}
'''),
    '2613-enum': ('ok\n', '''enum Tree { Leaf(Int), Many(Map[Int, Tree]) }
func main() {
    val t = Tree.Leaf(1)
    println("ok")
}
'''),
    '2868': ('1\n6\n', '''object Node {
    var v: Int
    var next: Box[Node]
    init(v: Int) {
        self.v = v
        self.next = Box.null()
    }
    readonly func sum() -> Int {
        if self.next.is_null() { return self.v }
        return self.v + self.next.unwrap().sum()
    }
}
func main() {
    var head = Node(1)
    println("{head.v}")
    var b = Node(2)
    b.next = Box(Node(3))
    head.next = Box(b.take())
    println("{head.sum()}")
}
'''),
    '2868-two': ('y long enough for the heap, really 3\n3\n', '''object B {
    var a: Box[A]
    var xs: [Int]
    init() {
        self.a = Box.null()
        self.xs = [1, 2, 3]
    }
}
object A {
    var b: Box[B]
    var s: String
    init(s: String) {
        self.b = Box.null()
        self.s = s + " long enough for the heap, really"
    }
}
var g = A("global")
func main() {
    var a = A("x")
    var b = B()
    b.a = Box(A("y"))
    a.b = Box(b.take())
    println("{a.b.unwrap().a.unwrap().s} {a.b.unwrap().xs.len()}")
    g.b = Box(B())
    println("{g.b.unwrap().xs.len()}")
}
'''),
    '3032-enum': ('done\n', '''enum Load {
    Empty,
    Many([Int]),
}
object Wide {
    var b: Box[Load]
    init() { self.b = Box[Load](Load.Many([1, 2])) }
}
func main() {
    val w = Wide()
    println("done")
}
'''),
    '3032-list': ('done\n', PRELUDE + '''object Wide {
    var b: Box[[Show]]
    init() { self.b = Box[[Show]]([Loud("a"), Loud("b")]) }
}
func main() {
    val w = Wide()
    println("done")
}
'''),
    '2613-optional': ('1\n', '''object OptN {
    var xs: [Int]
    var next: [OptN?]
    init() {
        self.xs = [3, 4]
        self.next = []
    }
}
func main() {
    var n = OptN()
    n.next.push(OptN())
    println("{n.next.len()}")
}
'''),
}


def program(holder, route, elem):
    """The program of a cell, or None where the cell says nothing."""
    ty, empty, fill, inline, copies = ROUTES[route]
    name, decl, value = ELEMS[elem]
    recursive = elem in RECURSIVE
    if recursive and (inline or empty is None):
        return None
    if (route in ('set', 'mapkey')) != (elem == 'key'):
        return None
    if elem == 'back' and 'box' not in route:
        return None
    if route == 'boxtuple' and name == 'Show':
        return None     # `(1, Loud(..))` is no `(Int, Show)` where it is an argument
    if holder in ('impl', 'held') and elem == 'iface' and inline:
        return None     # an implementor that holds its interface inline
    generic = holder.startswith('gen')
    inst = 'H[Int]' if generic else 'H'
    if holder in ('enu', 'genenu'):
        make = 'H.Has(mk(d))'
    else:
        make = inst + '(mk(d), 1)'
    # The element as the holder's own declaration names it, and outside.
    inside = ty.format(E='H[U]' if generic and elem == 'self' else name.replace('{H}', 'H'))
    outside_e = name.replace('{H}', inst)
    outside = ty.format(E=outside_e)
    v = value.replace('{W}', 'wrap(d - 1)')
    body = '    ' + fill.format(E=outside_e, V=v) + '\n'
    src = PRELUDE
    src += decl.format(G=inst, W='wrap(d - 1)') if recursive else decl
    src += HOLDERS[holder].format(T=inside)
    src += 'func mk(d: Int) -> %s {\n' % outside
    if empty is not None:
        e = empty.format(E=outside_e)
        if not fill.rsplit('\n', 1)[-1].strip().startswith('return'):
            src += '    var m: %s = %s\n    if d > 0 {\n' % (outside, e)
            src += '    ' + body.replace('\n    ', '\n        ') + '    }\n    return m\n}\n'
        else:
            src += '    if d <= 0 { return %s }\n%s}\n' % (e, body)
    else:
        src += body + '}\n'
    src += 'func wrap(d: Int) -> %s { return %s }\n' % (inst, make)
    src += 'func main() {\n    val a = wrap(2)\n'
    if copies:
        src += '    val b = a.copy()\n'
    if holder == 'held':
        src += '    val q: Show = Q(wrap(1))\n    println("{q.show()}")\n'
    src += '    val l: Show = Loud("abc")\n    println("ok {l.show()}")\n}\n'
    return src


def run_cell(args, cell, out):
    name = '-'.join(cell)
    want, src = ISSUES[cell[1]] if cell[0] == 'issue' else (None, program(*cell))
    path = os.path.join(out, name + '.iron')
    exe = os.path.join(out, name + '.exe')
    with open(path, 'w') as f:
        f.write(src)
    # (what a Box holds is read through an unchecked pointer)
    mode = ['--borrow-check=off'] if '.unwrap()' in src else []
    r = subprocess.run([args.ironc, 'build', *mode, path, '-o', exe], capture_output=True, text=True,
                       errors='replace', cwd=out)
    if r.returncode != 0:
        text = re.sub(r'\x1b\[[0-9;]*m', '', r.stdout + r.stderr)
        errs = [x for x in text.splitlines() if 'error' in x] or ['no message']
        kind = 'C' if 'clang exited' in text else 'refused'
        return name, '%s: %s' % (kind, errs[0].strip()[:200])
    cmd = [exe]
    if args.valgrind:
        # (a lock in an enum payload is never destroyed: #1871)
        leaks = 'no' if cell[0] in ('enu', 'genenu') and not ROUTES[cell[1]][4] else 'full'
        cmd = ['valgrind', '-q', '--error-exitcode=99', '--leak-check=' + leaks,
               '--errors-for-leak-kinds=definite,indirect', exe]
    r = subprocess.run(cmd, capture_output=True, text=True, errors='replace')
    os.unlink(exe)
    if want is None:
        want = '7\nok 3\n' if cell[0] == 'held' else 'ok 3\n'
    if r.returncode != 0 or r.stdout != want:
        return name, 'run: exit %d, %r %s' % (r.returncode, r.stdout[:80], r.stderr[:300])
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', '-j', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--keep')
    ap.add_argument('--valgrind', action='store_true')
    args = ap.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    cells = [('issue', i) for i in ISSUES]
    cells += [(h, r, e) for h in HOLDERS for r in ROUTES for e in ELEMS if program(h, r, e)]
    cells = [c for c in cells if args.only in '-'.join(c)][::args.stride]
    tmp = None
    out = args.keep
    if out:
        os.makedirs(out, exist_ok=True)
        out = os.path.abspath(out)
    else:
        tmp = tempfile.TemporaryDirectory()
        out = tmp.name
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for name, why in pool.map(lambda c: run_cell(args, c, out), cells):
            if why:
                failed += 1
                print('FAIL %s: %s' % (name, why))
    if tmp:
        tmp.cleanup()
    if failed or not cells:
        print('type_order_matrix: %d of %d programs failed' % (failed, len(cells)))
        return 1
    print('type_order_matrix OK: %d programs' % len(cells))
    return 0


if __name__ == '__main__':
    sys.exit(main())
