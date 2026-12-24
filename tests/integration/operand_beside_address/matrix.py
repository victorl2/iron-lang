#!/usr/bin/env python3
"""A value lent beside the place it lies in, which is given by address (#2542).

A call gives one operand by address (the receiver of a method that changes
it, a `var` argument) and lends another operand that is the same place or a
part of it. The callee changes the place through the address and then
reads what it was lent. Whatever the value owns and however the place is
reached, a default build of an accepted program reads no freed memory:
the call runs, or stops at a pin.

This writes one program for every combination that makes sense of

  kind     what is lent: an object that is `nocopy` and owns a String; one
           with a `nocopy` part and a list; one that owns a list; one with
           a list of interface values; one of Strings only; one with a
           map; one with a `drop` block; and a part of the object that is
           given by address: a list, a String, an object that owns a list,
           an interface value, a map
  place    where the object lies and how each of the two operands reaches
           it: a local, a global, a field of a local, a field behind a
           shared handle, an element of a list by subscript and by `get`
           in the four pairs, a value of a map by `get`, an element of a
           list laid out in columns, a value bound with `heap`
  callee   a method of the object, or a function with a `var` parameter
  change   what the callee does through the address between its two reads
           of what it was lent: grows a list or a map, replaces it,
           replaces a String, replaces the part; and the near miss:
           nothing

and requires

  - a default build of every program `ironc check` accepts makes no
    invalid read or write under valgrind;
  - it runs to its end or is stopped by the runtime with a message, never
    another way;
  - a near miss runs to its end;
  - a change that only releases counted parts (KEPT_CHANGES) runs to its
    end: the callee reads the parts it was given, or the value where it
    lies;
  - the cells of held() still end as they did: the open issue each
    waits for is named there.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--build-flag FLAG]...

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the keep of an operand changes). --expect-open
is for a compiler from before #2542: a program that reads freed memory is
counted and is no failure. --verdicts prints how each program ends.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BUILD_FLAGS = []

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Handler {
    func run() -> Int
    readonly func seen() -> Int
}
object Adder impl Handler {
    var total: Int
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var log: [String]
    init() {
        self.total = 0
        self.a = 1
        self.b = 2
        self.c = 3
        self.d = 4
        self.log = [name(0)]
    }
    func run() -> Int {
        self.total += 1
        for k in range(40) { self.log.push(name(self.total + k)) }
        return self.total
    }
    readonly func seen() -> Int { return self.total * 100 + self.log.len() + self.log[0].upper().len() }
}
object Tick impl Handler {
    var n: Int8
    init() { self.n = 0 }
    func run() -> Int {
        self.n += 1
        return Int(self.n)
    }
    readonly func seen() -> Int { return Int(self.n) }
}
func mkh(i: Int) -> Handler {
    if i % 2 == 0 { return Adder() }
    return Tick()
}
nocopy object Tok {
    var n: Int
    init() { self.n = 0 }
}
object Crate {
    var items: [String]
    var tag: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.tag = name(i + 2)
    }
}
'''

# kind: (declaration of the object E up to its methods, the type A of what
# is lent, the path from an E to what is lent ('' for the object itself),
# how a value `o` of type A is read as an Int, {change: statements on
# `self`})
KINDS = {
    'nocopy_string': ('''nocopy object E {
    var n: Int
    var s: String
    init(i: Int) {
        self.n = i
        self.s = name(i)
    }
''', 'E', '', '%s.s.upper().len() + %s.n',
        {'string': 'self.n += 10\n        self.s = name(self.n)'}),
    'nocopy_part_list': ('''object E {
    var tok: Tok
    var log: [String]
    var tag: String
    init(i: Int) {
        self.tok = Tok()
        self.log = [name(i)]
        self.tag = name(i + 1)
    }
''', 'E', '', '%s.log.len() + %s.log[0].upper().len() + %s.tag.upper().len()',
        {'grow': 'for k in range(40) { self.log.push(name(k)) }',
         'replace': 'self.log = [name(7), name(8)]',
         'string': 'self.tag = name(9)'}),
    'list': ('''object E {
    var log: [String]
    var tag: String
    init(i: Int) {
        self.log = [name(i)]
        self.tag = name(i + 1)
    }
''', 'E', '', '%s.log.len() + %s.log[0].upper().len() + %s.tag.upper().len()',
        {'grow': 'for k in range(40) { self.log.push(name(k)) }',
         'replace': 'self.log = [name(7), name(8)]',
         'string': 'self.tag = name(9)'}),
    'interface_list': ('''object E {
    var hs: [Handler]
    var n: Int
    init(i: Int) {
        self.hs = [mkh(i), mkh(i + 1)]
        self.n = 0
    }
''', 'E', '', '%s.n * 1000 + %s.hs.len() * 100 + %s.hs[0].seen()',
        {'grow': 'for k in range(40) { self.hs.push(mkh(k)) }',
         'replace': 'self.hs = [mkh(0)]',
         'element': 'self.n += self.hs[0].run()'}),
    'strings': ('''object E {
    var a: String
    var b: String
    init(i: Int) {
        self.a = name(i)
        self.b = name(i + 1)
    }
''', 'E', '', '%s.a.upper().len() + %s.b.upper().len()',
        {'string': 'self.a = name(9)\n        self.b = name(10)'}),
    'map': ('''object E {
    var by: Map[String, String]
    var tag: String
    init(i: Int) {
        self.by = Map()
        self.by.put("k", name(i))
        self.tag = name(i + 1)
    }
''', 'E', '', '%s.by.len() + %s.by.get("k").upper().len() + %s.tag.upper().len()',
        {'grow': 'for k in range(40) { self.by.put(name(k), name(k + 1)) }',
         'replace': 'self.by = Map()\n        self.by.put("k", name(3))',
         'string': 'self.tag = name(9)'}),
    'drop_block': ('''object E {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
    drop { self.n = 0 - 1 }
''', 'E', '', '%s.s.upper().len() + %s.n',
        {'string': 'self.s = name(9)'}),
    'part_list': ('''object E {
    var items: [String]
    var n: Int
    init(i: Int) {
        self.items = [name(i)]
        self.n = i
    }
''', '[String]', '.items', '%s.len() + %s[0].upper().len()',
        {'grow': 'for k in range(40) { self.items.push(name(k)) }',
         'replace': 'self.items = [name(7), name(8)]'}),
    'part_string': ('''object E {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
''', 'String', '.s', '%s.upper().len()',
        {'string': 'self.s = name(9)'}),
    'part_object': ('''object E {
    var c: Crate
    var n: Int
    init(i: Int) {
        self.c = Crate(i)
        self.n = i
    }
''', 'Crate', '.c', '%s.items.len() + %s.items[0].upper().len() + %s.tag.upper().len()',
        {'grow': 'for k in range(40) { self.c.items.push(name(k)) }',
         'replace': 'self.c = Crate(8)',
         'string': 'self.c.tag = name(9)'}),
    'part_interface': ('''object E {
    var h: Handler
    var n: Int
    init(i: Int) {
        self.h = Adder()
        self.n = i
    }
''', 'Handler', '.h', '%s.seen()',
        {'replace': 'self.h = Adder()',
         'element': 'self.n += self.h.run()'}),
    'part_map': ('''object E {
    var by: Map[String, String]
    var n: Int
    init(i: Int) {
        self.by = Map()
        self.by.put("k", name(i))
        self.n = i
    }
''', 'Map[String, String]', '.by', '%s.len() + %s.get("k").upper().len()',
        {'grow': 'for k in range(40) { self.by.put(name(k), name(k + 1)) }',
         'replace': 'self.by = Map()\n        self.by.put("k", name(3))'}),
}

# place: (globals, statements of main before the call, the operand given by
# address, the operand that is lent (before the path of the kind))
PLACES = {
    'local': ('', 'var x = E(1)\n', 'x', 'x'),
    'global': ('var g: E = E(1)\n', '', 'g', 'g'),
    'field': ('object Own {\n    var e: E\n    var k: Int\n    init() {\n        self.e = E(1)\n'
              '        self.k = 0\n    }\n}\n', 'var own = Own()\n', 'own.e', 'own.e'),
    'handle': ('object Own {\n    var e: E\n    var k: Int\n    init() {\n        self.e = E(1)\n'
               '        self.k = 0\n    }\n}\n', 'val own = shared Own()\n', 'own.e', 'own.e'),
    'elem_elem': ('', 'var xs: [E] = []\n    xs.push(E(1))\n    xs.push(E(2))\n', 'xs[0]', 'xs[0]'),
    'elem_get': ('', 'var xs: [E] = []\n    xs.push(E(1))\n    xs.push(E(2))\n', 'xs[0]', 'xs.get(0)'),
    'get_elem': ('', 'var xs: [E] = []\n    xs.push(E(1))\n    xs.push(E(2))\n', 'xs.get(0)', 'xs[0]'),
    'get_get': ('', 'var xs: [E] = []\n    xs.push(E(1))\n    xs.push(E(2))\n', 'xs.get(0)', 'xs.get(0)'),
    'global_elem': ('var gs: [E] = []\n', 'gs.push(E(1))\n    gs.push(E(2))\n', 'gs[0]', 'gs[0]'),
    'map_get': ('', 'var m = Map[String, E]()\n    m.put("a", E(1))\n', 'm.get("a")', 'm.get("a")'),
    'soa_elem': ('', 'var xs: [E, layout: soa] = []\n    xs.push(E(1))\n    xs.push(E(2))\n',
                 'xs[0]', 'xs[0]'),
    'soa_get': ('', 'var xs: [E, layout: soa] = []\n    xs.push(E(1))\n    xs.push(E(2))\n',
                'xs[0]', 'xs.get(0)'),
    'heap': ('', 'var x = heap E(1)\n', 'x', 'x'),
}
CALLEES = ('method', 'var_func')

# Cells that run to their end: the change releases counted parts only.
KEPT_CHANGES = ('none', 'string')


def held(kind, place, change):
    """The open issue that holds a cell and how the cell ends until it is
    closed, or None. A cell listed here must still end that way, so the
    list only shrinks.

    #1832: the receiver is what `get` lends of a value with a `nocopy`
    part and no interface value, and the method runs on a copy of its
    bytes; what the method releases is still named by the list or the map
    (and by the argument, which is the element). Where the method grows
    or replaces the list of such a value the program stops since #2420:
    the argument is lent as its bytes and the list it owns is pinned.
    #2580: a value bound with `heap` is lowered to its handle and nothing
    is kept for it.
    #2358: a list laid out in columns whose element has an interface
    field does not compile."""
    if kind in ('nocopy_string', 'nocopy_part_list') and change != 'none':
        stops = kind == 'nocopy_part_list' and change in ('grow', 'replace')
        if (place in ('get_elem', 'get_get') and not stops) or \
                (place == 'map_get' and change == 'string'):
            return '#1832', 'invalid'
    if place == 'heap' and change != 'none':
        if kind in ('list', 'map') or (kind == 'interface_list' and change != 'element') or \
                kind == 'drop_block':
            return '#2580', 'invalid'
    if kind == 'part_interface' and place in ('soa_elem', 'soa_get'):
        return '#2358', 'no-build'
    return None


def program(kind, place, callee, change):
    decl, ty, path, reader, changes = KINDS[kind]
    globs, setup, addr, lent = PLACES[place]
    if change != 'none' and change not in changes:
        return None
    read = reader.replace('%s', 'o')
    stmt = changes[change] if change != 'none' else 'self.n = self.n'
    if kind in ('nocopy_part_list', 'list', 'strings', 'map') and change == 'none':
        stmt = 'self.tag = self.tag' if kind != 'strings' else 'self.a = self.a'
    body = ('        val r = %s\n        %s\n        return r * 7 + %s\n' % (read, stmt, read))
    src = HEAD + decl
    if callee == 'method':
        src += '    func absorb(o: %s) -> Int {\n%s    }\n}\n' % (ty, body)
        call = '%s.absorb(%s%s)' % (addr, lent, path)
    else:
        src += '}\n'
        src += 'func absorb(var self_: E, o: %s) -> Int {\n%s}\n' % (
            ty, body.replace('self.', 'self_.').replace('        ', '    '))
        if addr.endswith(')'):
            return None        # what `get` lends is no `var` argument
        call = 'absorb(%s, %s%s)' % (addr, lent, path)
    src += globs
    src += 'func main() {\n    %s    println("before")\n    val n = %s\n' % (setup, call)
    src += '    println("n {n}")\n    println("end")\n}\n'
    return src


def matrix():
    out = []
    for kind in KINDS:
        for place in PLACES:
            for callee in CALLEES:
                for change in ('none', 'grow', 'replace', 'string', 'element'):
                    if program(kind, place, callee, change) is not None:
                        out.append(('%s-%s-%s-%s' % (kind, place, callee, change),
                                    kind, place, callee, change))
    return out


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, d, stem, src, valgrind):
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'check', stem + '.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc)
    rc, o, e = run([ironc, 'build'] + BUILD_FLAGS + [stem + '.iron', '-o', stem], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:]
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './' + stem], d)
    if 'Invalid read' in e or 'Invalid write' in e or 'Invalid free' in e:
        return 'invalid'
    if rc == 0 and o.endswith('end\n'):
        return 'clean'
    m = re.search(r'^iron: (.*)', e, re.M)
    if rc == -6 and m and o.startswith('before\n'):
        return 'stop: ' + m.group(1).strip()[:90]
    return 'rc=%d: %s' % (rc, e.strip()[:200])


def one(args):
    ironc, work, name, kind, place, callee, change, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    end = outcome(ironc, d, 'p', program(kind, place, callee, change), valgrind)
    problems, opens = [], []
    issue = held(kind, place, change)
    if issue and not end.startswith('rejected'):
        if not end.startswith(issue[1]):
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end))
        end = 'held by %s: %s' % (issue[0], end[:40])
    elif end == 'invalid':
        opens.append('reads freed memory')
    elif end.startswith('rejected'):
        pass
    elif end == 'clean':
        pass
    elif end.startswith('stop: '):
        if change in KEPT_CHANGES:
            problems.append('%s, expected to run to its end' % end)
    else:
        problems.append('ends %s' % end)
    return name, problems, opens, end


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, None, 1
    listing = expect_open = verdicts = False
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--only':
            only = argv[i + 1]; i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--build-flag':
            BUILD_FLAGS.append(argv[i + 1]); i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-open':
            expect_open = True
        elif a == '--verdicts':
            verdicts = True
        else:
            pos.append(a)
        i += 1
    cells = matrix()
    if only:
        cells = [c for c in cells if only in c[0]]
    cells = cells[::stride]
    if listing:
        for c in cells:
            print(c[0])
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('operand_beside_address_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
    bad = n_open = 0
    tally = {}
    for name, problems, opens, verdict in results:
        key = verdict.split(':')[0]
        tally[key] = tally.get(key, 0) + 1
        if verdicts:
            print('%-52s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d programs: %s; %d read freed memory, %d failed' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(tally.items())), n_open, bad))
    if bad:
        return 1
    print('operand_beside_address_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
