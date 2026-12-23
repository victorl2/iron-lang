#!/usr/bin/env python3
"""A built-in operation that runs the glue of the elements of a collection,
while a `drop` or `copy` block of an element reaches the same collection
under its own name (#2009).

`clear`, the assignment of the whole collection, `remove`, `put` over a
key, `pop`, `xs[i] = v`, a copy, a slice, `keys()` and `values()` run the
`drop` or the `copy` glue of the elements. That glue may run code of the
program, and the code may change or read the collection the operation is
working on. This writes one program for every combination of

  kind    the collection (KINDS below): a list of objects, of interface
          values, of lists, of optionals, of handles, of enums, a list
          kept in columns, a list in a field of a global object, a map,
          a set, a map and a set behind a `shared` handle
  op      the operation that runs the glue (per kind)
  block   what the `drop` block (for an operation that ends elements) or
          the `copy` block (for one that copies them) does: it replaces
          the collection, grows it, clears it, reads its length, reads an
          element, or, as a near miss, changes another collection

builds each in the default mode and runs it under valgrind. A program

  - never makes a memory error;
  - ends normally, or is stopped by the pin of the storage a copy reads
    ("list changed while a pointer to one of its elements is in use"),
    or because the collection holds elements again when the operation
    that ended its elements is over ("collection changed while its
    elements were ending"), or by a panic of the block itself;
  - as a near miss ends normally, prints "after", and loses no memory;
  - ends as outcomes.txt records (the programs that stop; every other
    one runs), so that a change of what stops is seen;
  - or is listed in KNOWN with the issue that holds its cause, and then
    still makes a memory error.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept] [--print-outcomes]

--stride N takes every Nth program (the test suite runs one in four; the
whole matrix is run by hand when the walks are changed).

--expect-unkept is for a compiler from before the change: memory errors
are counted and not failures (the evidence of what the change closed).
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'
CHANGED = 'collection changed while its elements were ending'
STOPS = (PIN, CHANGED, 'destructor panicked', 'index out of bounds', 'key not found')

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var armed = 0
var elsewhere: [Int] = []
object T { var s: String
    init(s: String) { self.s = s } }
'''

# The element: BLOCK is `drop` or `copy`, ACTION what it does once, when
# the element numbered 6 meets the block while `armed` is set.
ELEMENT = '''object D%(impl)s {
    var n: Int
    var nm: String
    var h: shared T
    init(n: Int) { self.n = n
        self.nm = name(n)
        self.h = shared T(name(n + 100)) }
%(methods)s    %(block)s { if self.n == 6 and armed == 1 { armed = 0
        %(action)s } }
}
'''


def loop(stmt):
    return 'var i = 0\n        while i < 40 { %s\n            i += 1 }' % stmt


# kind -> (declarations after the element, impl clause, methods of the
# element, fill, length, actions, drop operations, copy operations)
KINDS = {}


def kind(name, **kw):
    kw.setdefault('impl', '')
    kw.setdefault('methods', '')
    kw.setdefault('before', '')
    KINDS[name] = kw


kind('list',
     glob='var g: [D] = []',
     fill='g.push(D(5))\n    g.push(D(6))\n    g.push(D(7))',
     length='g.len()',
     actions={
         'replace': 'g = [D(1), D(2), D(3), D(4)]',
         'grow': loop('g.push(D(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { println(g[0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [D(8)]',
         'set': 'g[1] = D(9)',
         'pop': 'g.pop()\n    g.pop()',
         'remove': 'g.remove(1)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
         'slice': 'val c = g[0..3]\n    println("copied {c.len()}")',
         'push': 'armed = 0\n    val d = D(6)\n    armed = 1\n    g.push(d)',
     })

kind('columns',
     glob='var g: [D, layout: soa] = []',
     fill='g.push(D(5))\n    g.push(D(6))\n    g.push(D(7))',
     length='g.len()',
     actions={
         'replace': 'g = [D(1), D(2), D(3), D(4)]',
         'grow': loop('g.push(D(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { println(g[0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [D(8)]',
         'set': 'g[1] = D(9)',
         'pop': 'g.pop()\n    g.pop()',
         'remove': 'g.remove(1)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
     })

kind('interface',
     before='interface Sh { func label() -> String }\n'
            'object Pl impl Sh { var k: Int\n    init(k: Int) { self.k = k }\n'
            '    func label() -> String { return "plain {self.k}" } }\n',
     impl=' impl Sh',
     methods='    func label() -> String { return self.h.s }\n',
     glob='var g: [Sh] = []',
     fill='g.push(D(5))\n    g.push(Pl(1))\n    g.push(D(6))\n    g.push(D(7))',
     length='g.len()',
     actions={
         'replace': 'g = [D(1), D(2), D(3), D(4)]',
         'grow': loop('g.push(D(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { println(g[0].label()) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [D(8)]',
         'set': 'g[2] = D(9)',
         'pop': 'g.pop()\n    g.pop()',
         'remove': 'g.remove(2)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
     })

kind('nested',
     glob='var g: [[D]] = []',
     fill='g.push([D(5), D(6), D(7)])\n    g.push([D(8)])',
     length='g.len()',
     actions={
         'replace': 'g = [[D(1)], [D(2)]]',
         'grow': loop('g.push([D(i + 10)])'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 and g[0].len() > 0 { println(g[0][0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [[D(8)]]',
         'set': 'g[0] = [D(9)]',
         'inner_clear': 'g[0].clear()',
         'inner_set': 'g[0][1] = D(9)',
         'remove': 'g.remove(0)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
         'inner_copy': 'val c = g[0].copy()\n    println("copied {c.len()}")',
         'slice': 'val c = g[0..2]\n    println("copied {c.len()}")',
     })

kind('optional',
     glob='var g: [D?] = []',
     fill='g.push(D(5))\n    g.push(D(6))\n    g.push(null)\n    g.push(D(7))',
     length='g.len()',
     actions={
         'replace': 'g = [D(1), D(2), D(3), D(4)]',
         'grow': loop('g.push(D(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { println("{g[0] != null}") }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [D(8)]',
         'set': 'g[1] = D(9)',
         'remove': 'g.remove(1)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
         'slice': 'val c = g[0..3]\n    println("copied {c.len()}")',
     })

kind('handle',
     glob='var g: [shared D] = []',
     fill='g.push(shared D(5))\n    g.push(shared D(6))\n    g.push(shared D(7))',
     length='g.len()',
     actions={
         'replace': 'g = [shared D(1), shared D(2), shared D(3), shared D(4)]',
         'grow': loop('g.push(shared D(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { println(g[0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [shared D(8)]',
         'set': 'g[1] = shared D(9)',
         'remove': 'g.remove(1)',
     },
     copies={})

kind('enum',
     glob='enum E { A(D), B(Int) }\nvar g: [E] = []',
     fill='g.push(E.A(D(5)))\n    g.push(E.A(D(6)))\n    g.push(E.B(1))\n    g.push(E.A(D(7)))',
     length='g.len()',
     actions={
         'replace': 'g = [E.A(D(1)), E.A(D(2)), E.B(3), E.B(4)]',
         'grow': loop('g.push(E.A(D(i + 10)))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { match g[0] { E.A(d) -> println(d.h.s)\n'
                 '            E.B(k) -> println("{k}") } }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [E.B(8)]',
         'set': 'g[1] = E.B(9)',
         'remove': 'g.remove(1)',
     },
     copies={
         'copy': 'val c = g.copy()\n    println("copied {c.len()}")',
         'slice': 'val c = g[0..3]\n    println("copied {c.len()}")',
     })

kind('field',
     glob='object Owner { var ds: [D]\n    init() { self.ds = [] } }\nvar o = Owner()',
     fill='o.ds.push(D(5))\n    o.ds.push(D(6))\n    o.ds.push(D(7))',
     length='o.ds.len()',
     actions={
         'replace': 'o.ds = [D(1), D(2), D(3), D(4)]',
         'owner': 'o = Owner()',
         'grow': loop('o.ds.push(D(i + 10))'),
         'clear': 'o.ds.clear()',
         'len': 'println("len {o.ds.len()}")',
         'read': 'if o.ds.len() > 0 { println(o.ds[0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'o.ds.clear()',
         'assign': 'o.ds = [D(8)]',
         'owner': 'o = Owner()',
         'set': 'o.ds[1] = D(9)',
         'remove': 'o.ds.remove(1)',
     },
     copies={
         'copy': 'val c = o.ds.copy()\n    println("copied {c.len()}")',
         'slice': 'val c = o.ds[0..3]\n    println("copied {c.len()}")',
         'push': 'armed = 0\n    val d = D(6)\n    armed = 1\n    o.ds.push(d)',
     })

# The same list behind a `shared` handle: the block may let the last handle
# go, and with it the object the list is a field of.
kind('handle_field',
     glob='object Owner { var ds: [D]\n    init() { self.ds = [] } }\nvar o = shared Owner()',
     fill='o.ds.push(D(5))\n    o.ds.push(D(6))\n    o.ds.push(D(7))',
     length='o.ds.len()',
     actions={
         'replace': 'o.ds = [D(1), D(2), D(3), D(4)]',
         'owner': 'o = shared Owner()',
         'grow': loop('o.ds.push(D(i + 10))'),
         'clear': 'o.ds.clear()',
         'len': 'println("len {o.ds.len()}")',
         'read': 'if o.ds.len() > 0 { println(o.ds[0].h.s) }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'o.ds.clear()',
         'assign': 'o.ds = [D(8)]',
         'owner': 'o = shared Owner()',
         'set': 'o.ds[1] = D(9)',
         'remove': 'o.ds.remove(1)',
     },
     copies={
         'copy': 'val c = o.ds.copy()\n    println("copied {c.len()}")',
         'slice': 'val c = o.ds[0..3]\n    println("copied {c.len()}")',
         'push': 'armed = 0\n    val d = D(6)\n    armed = 1\n    o.ds.push(d)',
     })

# A list of function values: the release of one runs the `drop` block of
# what it captured (the runtime's own list of closures).
kind('functions',
     glob='func mk(k: Int) -> func() -> Int { val d = D(k)\n'
          '    return func() -> Int { return d.n } }\n'
          'var g: [func() -> Int] = []',
     fill='g.push(mk(5))\n    g.push(mk(6))\n    g.push(mk(7))',
     length='g.len()',
     actions={
         'replace': 'g = [mk(1), mk(2), mk(3), mk(4)]',
         'grow': loop('g.push(mk(i + 10))'),
         'clear': 'g.clear()',
         'len': 'println("len {g.len()}")',
         'read': 'if g.len() > 0 { val f = g[0]\n            println("{f()}") }',
         'none': 'elsewhere.push(1)',
     },
     drops={
         'clear': 'g.clear()',
         'assign': 'g = [mk(8)]',
         'set': 'g[1] = mk(9)',
         'pop': 'g.pop()\n    g.pop()',
         'remove': 'g.remove(1)',
     },
     copies={})

# The collection is a field of a list element, or of an object behind two
# handles: the block may end the element or the object the collection is
# in. (The assignment of such a field is #2805.)
IFACE_BEFORE = ('interface Sh { func label() -> String }\n'
                'object Pl impl Sh { var k: Int\n    init(k: Int) { self.k = k }\n'
                '    func label() -> String { return "plain {self.k}" } }\n')
for kname, elem, extra in (('row', 'D', {}),
                           ('row_interface', 'Sh', {'before': IFACE_BEFORE, 'impl': ' impl Sh',
                                                    'methods': '    func label() -> String { return self.h.s }\n'})):
    kind(kname,
         glob='object Row { var ds: [%s]\n    init() { self.ds = [] } }\nvar g: [Row] = []' % elem,
         fill='g.push(Row())\n    g[0].ds.push(D(5))\n    g[0].ds.push(D(6))\n    g[0].ds.push(D(7))',
         length='g.len()',
         actions={
             'owner': 'g = []',
             'owner_grow': loop('g.push(Row())'),
             'owner_clear': 'g.clear()',
             'grow': loop('g[0].ds.push(D(i + 10))'),
             'clear': 'g[0].ds.clear()',
             'len': 'println("len {g[0].ds.len()}")',
             'none': 'elsewhere.push(1)',
         },
         drops={
             'clear': 'g[0].ds.clear()',
             'set': 'g[0].ds[1] = D(9)',
             'pop': 'g[0].ds.pop()\n    g[0].ds.pop()',
             'remove': 'g[0].ds.remove(1)',
         },
         copies={
             'copy': 'val c = g[0].ds.copy()\n    println("copied {c.len()}")',
         }, **extra)
    kind('two_handles' + kname[3:],
         glob='object Row { var ds: [%s]\n    init() { self.ds = [] } }\n'
              'object Hold { var o: shared Row\n    init(o: shared Row) { self.o = o } }\n'
              'var b = shared Hold(shared Row())' % elem,
         fill='b.o.ds.push(D(5))\n    b.o.ds.push(D(6))\n    b.o.ds.push(D(7))',
         length='b.o.ds.len()',
         actions={
             'owner': 'b.o = shared Row()',
             'outer': 'b = shared Hold(shared Row())',
             'grow': loop('b.o.ds.push(D(i + 10))'),
             'clear': 'b.o.ds.clear()',
             'len': 'println("len {b.o.ds.len()}")',
             'none': 'elsewhere.push(1)',
         },
         drops={
             'clear': 'b.o.ds.clear()',
             'set': 'b.o.ds[1] = D(9)',
             'pop': 'b.o.ds.pop()\n    b.o.ds.pop()',
             'remove': 'b.o.ds.remove(1)',
         },
         copies={
             'copy': 'val c = b.o.ds.copy()\n    println("copied {c.len()}")',
         }, **extra)

MAP_ACTIONS = {
    'replace': 'g = %(new)s\n        g.put(name(1), D(1))',
    'grow': loop('g.put(name(i + 10), D(i + 10))'),
    'clear': 'g.clear()',
    'remove': 'g.remove(name(7))',
    'len': 'println("len {g.len()}")',
    'read': 'if g.has(name(5)) { println("{g.get(name(5)).n}") }',
    'none': 'elsewhere.push(1)',
}
MAP_DROPS = {
    'clear': 'g.clear()',
    'assign': 'g = %(new)s',
    'remove': 'g.remove(name(6))',
    'put_over': 'g.put(name(6), D(9))',
}
MAP_COPIES = {
    'values': 'val c = g.values()\n    println("copied {c.len()}")',
    'get': 'val d = g.get(name(6))\n    println("copied {d.n}")',
}
for kname, decl, new in (('map', 'var g = Map[String, D]()', 'Map[String, D]()'),
                         ('shared_map', 'var g: shared Map[String, D] = shared Map[String, D]()',
                          'shared Map[String, D]()')):
    kind(kname, glob=decl,
         fill='g.put(name(5), D(5))\n    g.put(name(6), D(6))\n    g.put(name(7), D(7))',
         length='g.len()',
         actions={k: v % {'new': new} for k, v in MAP_ACTIONS.items()},
         drops={k: v % {'new': new} for k, v in MAP_DROPS.items()},
         copies=dict(MAP_COPIES, **({'copy': 'val c = g.copy()\n    println("copied {c.len()}")'}
                                    if kname == 'map' else {})))

SET_METHODS = ('    pure func hash() -> Int { return self.n }\n'
               '    pure func equals(other: Hashable) -> Bool {\n'
               '        if other is D { return self.n == other.n }\n'
               '        return false }\n')
for kname, decl, new in (('set', 'var g = Set[D]()', 'Set[D]()'),
                         ('shared_set', 'var g: shared Set[D] = shared Set[D]()', 'shared Set[D]()')):
    kind(kname, impl=' impl Hashable', methods=SET_METHODS, glob=decl,
         fill='g.add(D(5))\n    g.add(D(6))\n    g.add(D(7))\n    val probe = D(6)',
         length='g.len()',
         actions={
             'replace': 'g = %s\n        g.add(D(1))' % new,
             'grow': loop('g.add(D(i + 10))'),
             'clear': 'g.clear()',
             'len': 'println("len {g.len()}")',
             'none': 'elsewhere.push(1)',
         },
         drops={
             'clear': 'g.clear()',
             'assign': 'g = %s' % new,
             'remove': 'g.remove(probe)',
         },
         copies=({'copy': 'val c = g.copy()\n    println("copied {c.len()}")'}
                 if kname == 'set' else {}))


def programs():
    out = []
    for kname, k in KINDS.items():
        for block, ops in (('drop', k['drops']), ('copy', k['copies'])):
            for oname, op in ops.items():
                for aname, action in k['actions'].items():
                    element = ELEMENT % {'impl': k['impl'], 'methods': k['methods'],
                                         'block': block, 'action': action}
                    # The element is declared before what names it, and after
                    # what it names.
                    src = (PRELUDE + k['before'] + element + k['glob'] + '\n'
                           'func main() {\n    ' + k['fill'] + '\n    armed = 1\n'
                           '    println("before")\n    ' + op + '\n    armed = 0\n'
                           '    println("after {' + k['length'] + '}")\n}\n')
                    out.append(('%s-%s_%s-%s' % (kname, block, oname, aname), src))
    return out


# What each program does: `stops` (one of STOPS, exit 134) or `runs` (exit
# 0). Written by --print-outcomes; a program that is not listed runs.
OUTCOMES_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'outcomes.txt')


def load_outcomes():
    stops = set()
    if os.path.exists(OUTCOMES_FILE):
        for line in open(OUTCOMES_FILE):
            line = line.split('#')[0].strip()
            if line:
                stops.add(line)
    return stops


# Cells that still read freed memory, each for a cause of its own that is
# not a walk of a collection, with the issue that holds it. A program
# listed here must still make a memory error: the list only shrinks.
KNOWN = {
    # A handle stored to a global is read back from the stored value after
    # the release of the old one ran a `drop` block that assigned the global.
    'handle_field-drop_owner-owner': 2804,
    'shared_map-drop_assign-replace': 2804,
    'shared_set-drop_assign-replace': 2804,
    # An assignment to a field drops the old value where it lies, through a
    # handle the `drop` block lets go.
    'handle_field-drop_assign-owner': 2805,
}


def run_one(args):
    ironc, work, name, src, unkept = args
    path = os.path.join(work, name + '.iron')
    binp = os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', name + '.iron', '-o', name + '.bin'], cwd=work,
                           capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'build-timeout', ''
    if b.returncode != 0:
        return name, 'build', (b.stdout + b.stderr)[-600:]
    cmd = ['valgrind', '-q', '--error-exitcode=77']
    if name.endswith('-none'):
        cmd += ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect']
    try:
        r = subprocess.run(cmd + [binp], capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'timeout', ''
    memory = re.search(r'^==\d+== ', r.stderr, re.M) is not None
    if memory:
        return name, 'memory', r.stderr[:900]
    if r.returncode == 0:
        if 'after' not in r.stdout:
            return name, 'output', r.stdout[-300:]
        return name, 'runs', ''
    if r.returncode in (134, -6) and any(s in r.stderr for s in STOPS):
        if 'before' not in r.stdout:
            return name, 'output', r.stdout[-300:]
        return name, 'stops', next(s for s in STOPS if s in r.stderr)
    return name, 'exit %d' % r.returncode, r.stderr[:600]


def main():
    argv = sys.argv[1:]
    flags = {'-j': '4', '--only': None, '--stride': '1'}
    pos = []
    listing = unkept = printing = False
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in flags:
            flags[a] = argv[i + 1]
            i += 2
            continue
        if a == '--list':
            listing = True
        elif a == '--expect-unkept':
            unkept = True
        elif a == '--print-outcomes':
            printing = True
        else:
            pos.append(a)
        i += 1
    progs = programs()
    if flags['--only']:
        progs = [p for p in progs if flags['--only'] in p[0]]
    progs = progs[::int(flags['--stride'])]
    if listing:
        for name, _ in progs:
            print(name)
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('glue_walk_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    expected_stops = load_outcomes()
    with ThreadPoolExecutor(max_workers=int(flags['-j'])) as pool:
        results = list(pool.map(run_one, [(ironc, work, n, s, unkept) for n, s in progs]))
    failures = 0
    counts = {}
    for name, outcome, detail in results:
        counts[outcome] = counts.get(outcome, 0) + 1
        if printing:
            if outcome == 'stops':
                print('%s   # %s' % (name, detail))
            elif outcome != 'runs':
                print('# %s: %s' % (name, outcome))
            continue
        if outcome == 'memory' and unkept:
            print('unkept: %s' % name)
            continue
        if name in KNOWN and not unkept:
            if outcome != 'memory':
                failures += 1
                print('FAIL %s: listed as known for #%d and makes no memory error (%s): '
                      'take it off KNOWN' % (name, KNOWN[name], outcome))
            continue
        bad = None
        if outcome not in ('runs', 'stops'):
            bad = outcome
        elif name.endswith('-none') and outcome != 'runs':
            bad = 'a near miss is stopped (%s)' % detail
        elif not unkept and (outcome == 'stops') != (name in expected_stops):
            bad = '%s, and outcomes.txt says %s' % (
                outcome, 'stops' if name in expected_stops else 'runs')
        if bad:
            failures += 1
            print('FAIL %s: %s\n%s' % (name, bad, detail))
    print('glue_walk_matrix: %d programs, %s' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(counts.items()))))
    if failures:
        print('glue_walk_matrix FAILED (%d)' % failures)
        return 1
    print('glue_walk_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
