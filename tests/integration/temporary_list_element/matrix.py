#!/usr/bin/env python3
"""An element read from a list that is a temporary (#2550).

`get`, `get_unchecked` and the subscript read an element of a list, of a
list inside an element, or of an array of fixed size that a call returned.
The temporary lives until the statement has used the element, or until the
loop or the match that reads it is left, and is released once.

This writes one program for every combination of

  kind      what the element is: a number, a String, an object that owns a
            String, an object that owns a list, an interface value, a
            `nocopy` object with a `drop` block, an object that holds one
  way       how the element is reached: `mk().get(1)`, `mk().get_unchecked(1)`,
            `mk()[1]`; through a list in an element of the temporary, by
            `get` and by subscript at each of the two steps; through a
            list of lists in the same four ways; `get`, `get_unchecked`
            and the subscript of an array of fixed size; through a list
            in an array of fixed size, an array of fixed size in one, and
            a list in a field of an object that a call returned
  consumer  what reads it: an interpolation, an argument, a binding, a
            condition, the condition of a loop, a `return`, a lambda, two
            temporaries in one statement; and a `for` loop over the row
            the element is in, and a `match` on an element that is an enum

and requires of every program `ironc check` accepts in the default mode

  - it builds, runs to its end and prints the value read;
  - valgrind reports no invalid read, write or free and no lost block;
  - every `drop` block of the temporaries runs once, and after the
    statement where the statement prints what it read;
  - the cells of held() still end as they did: the open issue each waits
    for is named there.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts]

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the keep of a temporary changes). --expect-open
is for a compiler from before #2550: a program that fails is counted and
is no failure. --verdicts prints how each program ends.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor


def name_of(i):
    return 'name number %d long enough for the heap' % i


NAME_LEN = len(name_of(1))

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
enum Option[T] { Some(T), None }
'''

# kind: (declarations, type, constructor of element i, the number read
#        through element `e`, that number for element i, copied by a
#        binding, how many times the number names `e` when the element
#        has a drop block that prints a line and 0 when it has none)
KINDS = {
    'int': ('', 'Int', lambda i: '%d' % (40 + i), lambda e: '(%s + 0)' % e,
            lambda i: 40 + i, True, 0),
    'string': ('', 'String', lambda i: 'name(%d)' % i, lambda e: '%s.len()' % e,
               lambda i: NAME_LEN, True, 0),
    'object': ('''object Tagged {
    var tag: String
    var n: Int
    init(i: Int) {
        self.tag = name(i)
        self.n = i
    }
}
''', 'Tagged', lambda i: 'Tagged(%d)' % i, lambda e: '(%s.tag.len() + %s.n)' % (e, e),
               lambda i: NAME_LEN + i, True, 0),
    'owner': ('''object Bag {
    var ss: [String]
    var n: Int
    init(i: Int) {
        self.ss = [name(i), name(i)]
        self.n = i
    }
}
''', 'Bag', lambda i: 'Bag(%d)' % i,
              lambda e: '(%s.ss.get(1).len() + %s.ss[0].len() + %s.n)' % (e, e, e),
              lambda i: 2 * NAME_LEN + i, True, 0),
    'interface': ('''interface Shape { func area() -> Int }
object Square impl Shape {
    var side: Int
    var label: String
    init(i: Int) {
        self.side = i
        self.label = name(i)
    }
    readonly func area() -> Int { return self.side + self.label.len() }
}
''', 'Shape', lambda i: 'Square(%d)' % i, lambda e: '%s.area()' % e,
                  lambda i: NAME_LEN + i, True, 0),
    'nocopy': ('''nocopy object Res {
    var n: Int
    var label: String
    init(i: Int) {
        self.n = i
        self.label = name(i)
    }
    drop { println("drop {self.n}") }
}
''', 'Res', lambda i: 'Res(%d)' % i, lambda e: '(%s.n + %s.label.len())' % (e, e),
               lambda i: NAME_LEN + i, False, 2),
    'holder': ('''nocopy object Res {
    var n: Int
    var label: String
    init(i: Int) {
        self.n = i
        self.label = name(i)
    }
    drop { println("drop {self.n}") }
}
object Holder {
    var r: Res
    init(i: Int) { self.r = Res(i) }
}
''', 'Holder', lambda i: 'Holder(%d)' % i, lambda e: '(%s.r.n + %s.r.label.len())' % (e, e),
               lambda i: NAME_LEN + i, False, 2),
}

LIST = '''func mk() -> [T] {
    var r: [T] = []
    r.push(NEW0)
    r.push(NEW1)
    return r.take()
}
'''
INNER = LIST + '''object Wrap {
    var xs: [T]
    init() { self.xs = mk() }
}
func wraps() -> [Wrap] {
    var r: [Wrap] = []
    r.push(Wrap())
    return r.take()
}
'''
GRID = LIST + '''func grid() -> [[T]] {
    var r: [[T]] = []
    r.push(mk())
    return r.take()
}
'''
FIXED = 'func fixed() -> [T; 2] { return [NEW0, NEW1] }\n'
FIXED_OF_LISTS = LIST + 'func fixed_lists() -> [[T]; 2] { return [mk(), mk()] }\n'
FIXED_OF_FIXED = 'func fixed_rows() -> [[T; 2]; 1] { return [[NEW0, NEW1]] }\n'
FIELD = LIST + '''object Crate {
    var xs: [T]
    init() { self.xs = mk() }
}
func crate() -> Crate { return Crate() }
'''
OPTS = '''func opts() -> [Option[T]] {
    var r: [Option[T]] = []
    r.push(Option.Some(NEW1))
    return r.take()
}
'''

# way: (declarations, the element, the row the element is in or None)
WAYS = {
    'list_get': (LIST, 'mk().get(1)', None),
    'list_unchecked': (LIST, 'mk().get_unchecked(1)', None),
    'list_index': (LIST, 'mk()[1]', None),
    'inner_get_get': (INNER, 'wraps().get(0).xs.get(1)', 'wraps().get(0).xs'),
    'inner_get_index': (INNER, 'wraps().get(0).xs[1]', None),
    'inner_index_get': (INNER, 'wraps()[0].xs.get(1)', 'wraps()[0].xs'),
    'inner_index_index': (INNER, 'wraps()[0].xs[1]', None),
    'grid_get_get': (GRID, 'grid().get(0).get(1)', 'grid().get(0)'),
    'grid_get_index': (GRID, 'grid().get(0)[1]', 'grid().get_unchecked(0)'),
    'grid_index_get': (GRID, 'grid()[0].get(1)', 'grid()[0]'),
    'grid_index_index': (GRID, 'grid()[0][1]', None),
    'fixed_get': (FIXED, 'fixed().get(1)', None),
    'fixed_unchecked': (FIXED, 'fixed().get_unchecked(1)', None),
    'fixed_index': (FIXED, 'fixed()[1]', None),
    # A list in the bytes of a temporary: the temporary is kept as a whole
    # (#2655), and the element of the list is read in it.
    'fixed_lists_index_index': (FIXED_OF_LISTS, 'fixed_lists()[1][1]', None),
    'fixed_lists_index_get': (FIXED_OF_LISTS, 'fixed_lists()[1].get(1)', None),
    'fixed_lists_get_get': (FIXED_OF_LISTS, 'fixed_lists().get(1).get(1)', 'fixed_lists().get(1)'),
    'fixed_lists_get_index': (FIXED_OF_LISTS, 'fixed_lists().get(1)[1]', None),
    'fixed_rows_get_get': (FIXED_OF_FIXED, 'fixed_rows().get(0).get(1)', 'fixed_rows().get(0)'),
    'fixed_rows_get_index': (FIXED_OF_FIXED, 'fixed_rows().get(0)[1]', None),
    'field_index': (FIELD, 'crate().xs[1]', None),
    'field_get': (FIELD, 'crate().xs.get(1)', None),
}

# How many objects a temporary of the way holds, when not two.
OBJECTS = {'fixed_lists_index_index': 4, 'fixed_lists_index_get': 4, 'fixed_lists_get_get': 4,
           'fixed_lists_get_index': 4}

# A number read through the steps of a part of a temporary is copied out of
# it, and the temporary may end with that read (#2655).
READ_ENDS = {'fixed_lists_index_index', 'field_index'}

# consumer: (top-level declarations, statements of main, how many times
#            the number is read, whether the value is printed before the
#            temporary ends, whether the number is read through the
#            temporary itself: it is then made once for each time the
#            number names the element)
CONSUMERS = {
    'interpolation': ('', 'println("v {NUM(E)}")', 1, True, True),
    'argument': ('func use(x: T) -> Int { return NUM(x) }\n', 'println("v {use(E)}")', 1, True, False),
    'binding': ('', 'val x = E\nprintln("v {NUM(x)}")', 1, False, False),
    'condition': ('', 'if NUM(E) == V { println("v {V}") }', 1, False, True),
    'loop_condition': ('', 'var i = 0\nwhile i < 2 and NUM(E) == V { i += 1 }\nprintln("v {V}")',
                       2, False, True),
    'return': ('func pick() -> Int { return NUM(E) }\n', 'println("v {pick()}")', 1, False, True),
    'lambda': ('', 'val f = func() -> Int { return NUM(E) }\nprintln("v {f()}")', 1, False, True),
    'twice': ('', 'println("v {NUM(E) + NUM(E) - V}")', 2, True, True),
}


def held(kind, way, consumer):
    """(issue, how the program ends) for a cell an open issue holds."""
    return None


def fill(text, kind):
    decls, typ, new, num, value, copied, drops = KINDS[kind]
    text = text.replace('NEW0', new(0)).replace('NEW1', new(1))
    return re.sub(r'\bT\b', typ, text)


def numbered(text, kind, elem):
    """NUM(x) and NUM(E) written out for the kind."""
    num = KINDS[kind][3]
    text = text.replace('NUM(E)', num(elem)).replace('NUM(x)', num('x'))
    return text.replace('(E)', '(%s)' % elem).replace('= E', '= %s' % elem)


def program(kind, way, consumer):
    decls, typ, new, num, value, copied, drops = KINDS[kind]
    if consumer == 'for':
        wdecls, elem, row = WAYS[way]
        top = ''
        body = 'var n = 0\nfor x in %s { n += %s }\nprintln("v {n}")' % (row, num('x'))
        expect, made, objects, before = value(0) + value(1), 1, OBJECTS.get(way, 2), False
    elif consumer == 'match':
        wdecls = OPTS
        subject = 'opts().get(0)' if way == 'opts_get' else 'opts()[0]'
        top = ''
        body = ('match %s {\n    Option.Some(x) -> println("v {%s}")\n'
                '    Option.None -> println("none")\n}' % (subject, num('x')))
        expect, made, objects, before = value(1), 1, 1, True
    else:
        wdecls, elem, row = WAYS[way]
        top, body, made, before, direct = CONSUMERS[consumer]
        expect, objects = value(1), OBJECTS.get(way, 2)
        if direct and drops:
            made *= drops
        if direct and way in READ_ENDS:
            before = False
        top = numbered(fill(top, kind), kind, elem)
        body = numbered(body, kind, elem).replace('V', '%d' % expect)
    src = PRELUDE + decls + fill(wdecls, kind) + top
    src += 'func main() {\n    println("before")\n'
    src += ''.join('    %s\n' % line for line in body.split('\n'))
    src += '    println("end")\n}\n'
    return src, expect, (made * objects if drops else 0), before


def matrix():
    cells = []
    for kind in KINDS:
        for way in WAYS:
            for consumer in CONSUMERS:
                if consumer == 'binding' and not KINDS[kind][5]:
                    continue   # E0286: a value that cannot be copied
                cells.append(('%s-%s-%s' % (kind, way, consumer), kind, way, consumer))
            if WAYS[way][2]:
                cells.append(('%s-%s-for' % (kind, way), kind, way, 'for'))
        for way in ('opts_get', 'opts_index'):
            cells.append(('%s-%s-match' % (kind, way), kind, way, 'match'))
    return cells


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, d, kind, way, consumer, valgrind):
    src, expect, drops, before = program(kind, way, consumer)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'check', 'p.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc)
    rc, o, e = run([ironc, 'build', 'p.iron', '-o', 'p'], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:]
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', '--leak-check=full',
                    '--errors-for-leak-kinds=definite', './p'], d)
    if 'Invalid read' in e or 'Invalid write' in e or 'Invalid free' in e:
        return 'invalid'
    if 'definitely lost' in e:
        return 'leak'
    if rc != 0:
        return 'rc=%d: %s' % (rc, e.strip()[:200])
    lines = o.split('\n')[:-1]
    value = 'v %d' % expect
    if not lines or lines[0] != 'before' or lines[-1] != 'end' or lines.count(value) != 1:
        return 'output: %r' % o[-200:]
    dropped = [l for l in lines if l.startswith('drop ')]
    if len(dropped) != drops:
        return 'drops: %d of %d' % (len(dropped), drops)
    if len(lines) != 3 + drops:
        return 'output: %r' % o[-200:]
    if drops and before and lines[1] != value:
        return 'drops: before the value is read'
    return 'clean'


def one(args):
    ironc, work, name, kind, way, consumer, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    end = outcome(ironc, d, kind, way, consumer, valgrind)
    problems = []
    issue = held(kind, way, consumer)
    if issue:
        if not end.startswith(issue[1]):
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end))
        end = 'held by %s: %s' % (issue[0], end[:40])
    elif end != 'clean' and not end.startswith('rejected'):
        problems.append('ends %s' % end)
    return name, problems, end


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
        print('temporary_list_element_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
    bad = 0
    tally = {}
    for name, problems, verdict in results:
        key = verdict.split(':')[0]
        tally[key] = tally.get(key, 0) + 1
        if verdicts:
            print('%-48s %s' % (name, verdict))
        for p in problems:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0
    print('%d programs: %s; %d failed' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(tally.items())), bad))
    if bad and not expect_open:
        return 1
    print('temporary_list_element_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
