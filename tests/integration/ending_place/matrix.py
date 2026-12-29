#!/usr/bin/env python3
"""A `drop` block runs while the program can still name the place of the
value that is ending (#2805, #2832, #2566, #2831, #2804).

The release of a value may run a `drop` block, and the block reaches the
place under its own name. This writes one program for every combination of

  kind    the value that ends: an object with a `drop` block, an object
          that holds one, a `shared` handle, a function value that captured
          one, a list, an optional, an interface value (small and large), an
          enum, a tuple, an array of fixed size, a bounded vector, a map
  place   where it is: a global, a field of a global object, a field behind
          a handle, behind two handles, of an element of a list, an element
          of an array of fixed size (#2832), and a global given to a `var`
          parameter
  event   `assign` (the place is assigned) or `end` (the program ends with
          the value in the place)
  block   what the block does, once: `same` assigns the same place, `owner`
          replaces what the place is reached through, `use` reads the place
          (calls it, when it is a function), `none` is the near miss

The value may also be one part of a global whose other parts are still
ending (`part_KIND-HOLDER-BLOCK`, #3213): the block of an object that ends
later assigns the part that has ended (`same`), reads it (`use`), or does
neither (`none`), for every kind above, a list of lists, an optional list, a
`Box` and a list whose elements run no code. The holder is an object, an
object inside an object, or an object whose block runs behind a handle (a
tuple and an array of fixed size: programs/stops_part_*).

builds it with --borrow-check=off and runs it under valgrind. A program never
makes a memory error. One that ends normally has run the `drop` block of
every object it made exactly once and printed "after" where the place was
used after the event; as a near miss it ends normally and loses no memory.
The others are stopped by one of STOPS. outcomes.txt lists the programs that
stop, so that a change of what stops is seen.

  matrix.py IRONC WORKDIR [-j N] [--only SUBSTRING] [--shard K/N]
            [--stride N] [--print-outcomes] [--expect-unkept]

programs/ holds single programs for places the matrix does not have, and
those of the issues: each prints what NAME.expected says, where a last line
"stops: TEXT" is the stop it ends with. They run with the first shard.

--shard K/N takes every Nth program from the Kth (0-based): the shards
together are the whole matrix. --expect-unkept counts faults and does not
fail (a compiler from before the change).
"""
import os
import re
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

PROGRAMS = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'programs')

STOPS = ('value assigned while it was ending',
         'shared object kept or replaced while it was ending',
         'function value called while it was ending',
         'collection changed while its elements were ending',
         # a list that is ending is empty (#2009)
         'index out of bounds',
         # programs/ only: the place is lent while the block changes it
         'list changed while a pointer to one of its elements is in use',
         'a part of a value that is in use was released',
         'that was already released')

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var armed = 0
var made = 0
var elsewhere = 0
object D%(impl)s {
    var id: Int
    var nm: String
    init() { made += 1
        self.id = made
        self.nm = name(made)
        println("new {made}") }
%(methods)s    drop { println("drop {self.id}")
        if armed == 1 and self.id == 1 { armed = 0
            act() } }
}
'''

# kind -> type, a fresh value, the use of the place P, declarations, impl
KINDS = {
    'object': ('D', 'D()', 'println(P.nm)', '', '', ''),
    'holder': ('H', 'H()', 'println("{P.s} {P.d.nm}")', '''object H { var s: String
    var d: D
    var t: String
    init() { self.s = name(100)
        self.d = D()
        self.t = name(200) } }
''', '', ''),
    'handle': ('shared H', 'shared H()', 'println("{P.d.nm} {P.t}")', '''object H { var d: D
    var t: String
    init() { self.d = D()
        self.t = name(200) } }
''', '', ''),
    'function': ('func() -> Void', 'hook()', 'P()', '''func hook() -> func() -> Void {
    val d = shared D()
    return func() { println("hook {d.nm}") }
}
''', '', ''),
    'list': ('[D]', '[D(), D()]', 'println("len {P.len()}")', '', '', ''),
    'optional': ('D?', 'D()', 'println("some {P != null}")', '', '', ''),
    'interface': ('Named', 'D()', 'println(P.tell())',
                  'object Other impl Named { var k: Int\n    init() { self.k = 1 }\n'
                  '    readonly func tell() -> String { return "other" } }\n',
                  ' impl Named', '    readonly func tell() -> String { return self.nm }\n'),
    'large': ('Named', 'Large()', 'println(P.tell())',
              'object Large impl Named { var s: String\n    var a: [Int; 12]\n    var d: D\n'
              '    var t: String\n    init() { self.s = name(100)\n        self.a = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]\n'
              '        self.d = D()\n        self.t = name(200) }\n'
              '    readonly func tell() -> String { return "{self.s} {self.d.nm} {self.t}" } }\n'
              'object Other impl Named { var k: Int\n    init() { self.k = 1 }\n'
              '    readonly func tell() -> String { return "other" } }\n',
              '', ''),
    'enum': ('E', 'E.Full(name(100), D(), name(200))', 'tell(P)', '''enum E {
    Empty,
    Full(String, D, String)
}
func tell(e: E) {
    match e {
        E.Full(s, _, t) -> { println("{s} {t}") }
        E.Empty -> { println("empty") }
    }
}
''', '', ''),
    'tuple': ('(String, shared D, String)', '(name(100), shared D(), name(200))',
              'tell(P)', 'func tell(t: (String, shared D, String)) {\n    val (a, _, b) = t\n'
              '    println("{a} {b}")\n}\n', '', ''),
    'fixed': ('[D; 2]', '[D(), D()]', 'println("{P[0].nm} {P[1].nm}")', '', '', ''),
    'bounded': ('[D; <=3]', '[D(), D()]', 'println("len {P.len()}")', '', '', ''),
    'map': ('Map[Int, D]', 'table()', 'println("len {P.len()} {P.has(key(1))}")',
            'func key(i: Int) -> Int { return i }\nfunc table() -> Map[Int, D] {\n'
            '    var m = Map[Int, D]()\n    m.put(1, D())\n    m.put(2, D())\n    return m\n}\n', '', ''),
}

OWN = '''object Own { var before: String
    var f: %(t)s
    var after: String
    init() { self.before = name(300)
        self.f = %(new)s
        self.after = name(400) } }
'''
# place -> (its name P, declarations, what replaces the owner)
PLACES = {
    'global': ('g', 'var g: %(t)s = %(new)s\n', None),
    'field': ('o.f', OWN + 'var o = Own()\n', 'o = Own()'),
    'handle': ('o.f', OWN + 'var o = shared Own()\n', 'o = shared Own()'),
    'handles': ('b.o.f', OWN + 'object Box2 { var o: shared Own\n    init() { self.o = shared Own() } }\n'
                'var b = shared Box2()\n', 'b = shared Box2()'),
    'element': ('xs[0].f', OWN + 'var xs: [Own] = [Own()]\n', 'xs = [Own()]'),
    'slot': ('xs[0]', 'var xs: [%(t)s; 2] = [%(new)s, %(new)s]\n', 'xs = [%(new)s, %(new)s]'),
    'given': ('g', 'var g: %(t)s = %(new)s\nfunc put(var p: %(t)s) { p = %(new)s }\n', None),
}


def programs():
    out = []
    for kname, (t, new, use, decl, impl, methods) in KINDS.items():
        iface = 'interface Named { readonly func tell() -> String }\n' if t == 'Named' else ''
        for pname, (place, pdecl, owner) in PLACES.items():
            for event in ('assign', 'end'):
                if pname == 'given' and event == 'end':
                    continue
                if pname == 'slot' and kname == 'tuple':
                    continue    # (an array cannot hold tuples, E0202)
                acts = {'same': '%s = %s' % (place, new), 'use': use.replace('P', place),
                        'none': 'elsewhere += 1'}
                if owner:
                    acts['owner'] = owner.replace('%(new)s', new)
                for aname, act in acts.items():
                    d = {'t': t, 'new': new}
                    step = ('put(%s)' if pname == 'given' else '%s = ' + new) % place
                    main = ['armed = 1', 'println("before")']
                    if event == 'assign':
                        main += [step, use.replace('P', place)]
                    main.append('println("after")')
                    src = (iface + PRELUDE % {'impl': impl, 'methods': methods} + decl + pdecl % d +
                           'func act() { %s }\n' % act + 'func main() {\n    ' + '\n    '.join(main) + '\n}\n')
                    out.append(('%s-%s-%s-%s' % (kname, pname, event, aname), src))
    return out


# Kinds that only the parts have.
PART_KINDS = {
    'lists': ('[[D]]', '[[D()], [D()]]', 'println("len {P.len()}")', '', '', ''),
    'maybe_list': ('[D]?', '[D()]', 'println("some {P != null}")', '', '', ''),
    'box': ('Box[D]', 'Box[D](D())', 'elsewhere += 1', '', '', ''),
    'names': ('[String]', '[name(100)]', 'println("len {P.len()}")', '', '', ''),
}

# holder -> (its declaration, the part that has ended when the block runs).
# The object whose block acts is made first (D 1) and ends after the part.
PART_HOLDERS = {
    'object': ("""object W { var a: D
    var f: %(t)s
    init() { self.a = D()
        self.f = %(new)s } }
var w = W()
""", 'w.f'),
    'inner': ("""object V { var f: %(t)s
    var k: Int
    init() { self.f = %(new)s
        self.k = 1 } }
object W { var a: D
    var v: V
    init() { self.a = D()
        self.v = V() } }
var w = W()
""", 'w.v.f'),
    'behind': ("""object V { var d: D
    init() { self.d = D() } }
object W { var a: shared V
    var f: %(t)s
    init() { self.a = shared V()
        self.f = %(new)s } }
var w = W()
""", 'w.f'),
}


def part_programs():
    out = []
    for kname, (t, new, use, decl, impl, methods) in list(KINDS.items()) + list(PART_KINDS.items()):
        iface = 'interface Named { readonly func tell() -> String }\n' if t == 'Named' else ''
        for hname, (hdecl, place) in PART_HOLDERS.items():
            for aname, act in (('same', '%s = %s' % (place, new)), ('use', use.replace('P', place)),
                               ('none', 'elsewhere += 1')):
                src = (iface + PRELUDE % {'impl': impl, 'methods': methods} + decl +
                       hdecl % {'t': t, 'new': new} + 'func act() { %s }\n' % act +
                       'func main() {\n    armed = 1\n    println("before")\n    println("after")\n}\n')
                out.append(('part_%s-%s-%s' % (kname, hname, aname), src))
    return out


def single_programs():
    out = {}
    for f in sorted(os.listdir(PROGRAMS)):
        if f.endswith('.iron'):
            path = os.path.join(PROGRAMS, f[:-5])
            out['program-' + f[:-5]] = (open(path + '.iron').read(), open(path + '.expected').read())
    return out


OUTCOMES_FILE = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'outcomes.txt')


def load_outcomes():
    stops = {}
    if os.path.exists(OUTCOMES_FILE):
        for line in open(OUTCOMES_FILE):
            name, _, text = line.partition('#')
            if name.strip():
                stops[name.strip()] = text.strip()
    return stops


def run_one(args):
    ironc, work, name, src = args
    with open(os.path.join(work, name + '.iron'), 'w') as f:
        f.write(src)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', name + '.iron', '-o', name + '.bin'], cwd=work,
                           capture_output=True, text=True, timeout=300)
        if b.returncode != 0:
            return name, 'build', (b.stdout + b.stderr)[-700:]
        binp = os.path.join(work, name + '.bin')
        r = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                            '--errors-for-leak-kinds=none', binp],
                           capture_output=True, text=True, timeout=300)
        os.remove(binp)
    except subprocess.TimeoutExpired:
        return name, 'timeout', ''
    if re.search(r'^==\d+== (Invalid|Conditional|Use of|Jump|Process|Syscall|Mismatched|Stack)', r.stderr, re.M):
        return name, 'memory', r.stderr[:900]
    if r.returncode in (134, -6):
        for s in STOPS:
            if s in r.stderr:
                return name, 'stops', (r.stdout + 'stops: ' + s + '\n' if name.startswith('program-') else s)
    if r.returncode != 0:
        return name, 'exit %d' % r.returncode, r.stderr[:600]
    if name.startswith('program-'):
        if 'definitely lost' in r.stderr:
            return name, 'leak', r.stderr[:900]
        return name, 'runs', r.stdout
    made = Counter(re.findall(r'^new (\d+)$', r.stdout, re.M))
    ended = Counter(re.findall(r'^drop (\d+)$', r.stdout, re.M))
    if made != ended:
        return name, 'drops', 'made %s\nended %s' % (sorted(made.items()), sorted(ended.items()))
    if 'after' not in r.stdout:
        return name, 'output', r.stdout[-300:]
    if name.endswith('-none') and 'definitely lost' in r.stderr:
        return name, 'leak', r.stderr[:900]
    return name, 'runs', ''


def main():
    flags = {'-j': '4', '--only': '', '--shard': '0/1', '--stride': '1'}
    pos, on = [], set()
    argv = iter(sys.argv[1:])
    for a in argv:
        if a in flags:
            flags[a] = next(argv)
        elif a.startswith('--'):
            on.add(a)
        else:
            pos.append(a)
    progs = [p for p in programs() + part_programs() if flags['--only'] in p[0]][::int(flags['--stride'])]
    k, n = map(int, flags['--shard'].split('/'))
    progs = progs[k::n]
    single = single_programs() if k == 0 else {}
    progs += [(name, v[0]) for name, v in single.items() if flags['--only'] in name]
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('ending_place_matrix SKIPPED (no valgrind)')
        return 0
    expected = load_outcomes()
    with ThreadPoolExecutor(int(flags['-j'])) as ex:
        results = list(ex.map(run_one, [(ironc, work) + p for p in progs]))
    failures = 0
    for name, outcome, detail in results:
        if '--print-outcomes' in on:
            if outcome == 'stops' and name not in single:
                print('%s   # %s' % (name, detail))
            continue
        if name in single:
            if outcome not in ('runs', 'stops') or detail != single[name][1]:
                failures += 1
                print('FAIL %s: %s, expected\n%s\ngot\n%s' % (name, outcome, single[name][1], detail))
            continue
        want = 'stops' if name in expected else 'runs'
        if outcome != want or (outcome == 'stops' and expected[name] != detail):
            failures += 1
            print('FAIL %s: %s, expected %s\n%s' % (name, outcome, want, detail))
    print('ending_place_matrix: %d programs, %s' % (
        len(results), ', '.join('%d %s' % (v, c) for c, v in sorted(Counter(r[1] for r in results).items()))))
    if failures and '--expect-unkept' not in on:
        print('ending_place_matrix FAILED (%d)' % failures)
        return 1
    print('ending_place_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
