#!/usr/bin/env python3
"""A part of the object behind a `shared` handle that belongs to no binding
(`get().one`, `handles()[0].shape`, `table.get("k").rows`), used in every
way a part is used (#2579).

The object owns the part, and whoever made the handle keeps the object
alive for as long as the part is used. So the program must do what the same
program does with the handle in a binding: `val h = get()` and `h.one`.
Read out of the handle as if the object were a temporary, the part was
copied, with the `nocopy` objects in it, and dropped by the reader while
the object still owned it.

One program is written for every combination of

  decl     the object with a `drop` block in the part can be copied or is
           declared `nocopy`
  way      how the handle is made: a function returns the handle of a
           global (`call`), or that of a new object (`fresh`); an element
           of a list a function returns (`list`); `get` of a map of
           handles (`map`)
  use      what is done with the part (USES), and, for a handle to a
           global, what a function value changes while it is in use
           (CHANGED by CHANGES)

and beside it its twin, which binds the handle first. Required of every
program `ironc check` accepts, in a build without the checker under valgrind:

  - no invalid read, write or free and no lost block;
  - it ends as the twin does: with status 0, or with the same message of
    the runtime;
  - it prints the same lines in the same order, the lines of the `drop`
    blocks aside;
  - the same `drop` blocks run, each as often as in the twin. A new object
    (`fresh`) is made each time the program names it: the blocks of whole
    objects may run more often.

A program that is rejected where the twin is accepted, or the other way
around, must be named in REJECTED; a cell of held() still ends as it did.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts]

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the lowering of a place changes).
--expect-open is for a compiler from before #2579: a program that ends
another way than its twin is counted and is no failure.
"""
import collections
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func area() -> Int }
@DECL Res impl Shape {
    var label: String
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.n = i
    }
    drop { println("drop {self.label}") }
    readonly func area() -> Int { return self.n }
    readonly func size() -> Int { return self.label.len() }
}
object Square impl Shape {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    readonly func area() -> Int { return 9 }
}
enum Ev { One(Res), Two(Int) }
object Inner {
    var r: Res
    var items: [String]
    var nums: [Int; 3]
    init(i: Int) {
        self.r = Res(i)
        self.items = [name(100), name(101)]
        self.nums = [1, 2, 3]
    }
}
object Store {
    var s: Shape
    var ss: [Shape]
    var e: Ev
    var o: Res?
    var os: [Inner]
    var xs: [Res]
    var fx: [Res; 2]
    var inner: Inner
    var child: shared Inner
    var m: Map[String, Res]
    var grid: [[Res]]
    var f: func(Int) -> Int
    init() {
        self.s = Res(1)
        self.ss = [Res(2), Square(3)]
        self.e = Ev.One(Res(4))
        self.o = Res(5)
        self.os = [Inner(6)]
        self.xs = [Res(7), Res(8)]
        self.fx = [Res(9), Res(10)]
        self.inner = Inner(11)
        self.child = shared Inner(12)
        self.m = Map()
        self.m.put("k", Res(13))
        self.grid = [[Res(14)], [Res(15), Res(16)]]
        self.f = func(i: Int) -> Int { return i + 1 }
    }
}
enum Bad { Oops(Int) }
var gs: shared Store = shared Store()
var table: Map[String, shared Store] = Map()
func get() -> shared Store { return gs }
func make() -> shared Store { return shared Store() }
func handles() -> [shared Store] { return [gs] }
func size(r: Res) -> Int { return r.label.len() }
func area(s: Shape) -> Int { return s.area() }
func count(xs: [Shape]) -> Int { return xs.len() }
func texts(xs: [String]) -> Int { return xs.len() }
func second(xs: [Int; 3]) -> Int { return xs[1] }
func maybe(r: Res?) -> Int {
    if r != null { return r.n }
    return 0
}
func payload(e: Ev) -> Int {
    match e {
        Ev.One(r) -> { return r.n }
        Ev.Two(n) -> { return n }
    }
}
func inner(i: Inner) -> Int { return i.r.n }
func bump(var r: Res) { r.n = r.n + 1 }
func same(a: Res, b: Res) -> Bool { return a.n == b.n }
func add(r: Res, i: Int) -> Int { return r.n + i }
func adds(s: String, i: Int) -> Int { return s.len() + i }
func good(i: Int) -> Result[Int, Bad] { return Result.Ok(i) }
func fails(i: Int) -> Result[Int, Bad] { return Result.Err(Bad.Oops(i)) }
func run(r: Res, f: func() -> Void) -> Int {
    f()
    return r.label.len() + r.n
}
func run_shape(s: Shape, f: func() -> Void) -> Int {
    f()
    return s.area()
}
func run_list(xs: [Res], f: func() -> Void) -> Int {
    f()
    return xs[0].n
}
func run_inner(i: Inner, f: func() -> Void) -> Int {
    f()
    return i.r.n
}
func then(f: func() -> Void, i: Int) -> Int {
    f()
    return i
}
object Taker {
    var k: Int
    init() { self.k = 1 }
    readonly func take(r: Res) -> Int { return r.n + self.k }
}
'''

# way: (statement before, the handle)
WAYS = {
    'call': ('', 'get()'),
    'fresh': ('', 'make()'),
    'list': ('', 'handles()[0]'),
    'map': ('table.put("k", gs)', 'table.get("k")'),
}

# use: the statements of main; `P` is the handle. With a key `func`, the
# statements are the body of a function that main calls.
USES = {
    'type_match': 'match P.s {\n    Res(r) -> { println("{r.n} {r.label}") }\n    Square(q) -> { println(q.tag) }\n}',
    'type_match_element': 'match P.ss[0] {\n    Res(r) -> { println("{r.n} {r.label}") }\n    Square(q) -> { println(q.tag) }\n}',
    'type_match_nested': 'match P.s {\n    Res(r) -> {\n        match P.ss[0] {\n            Res(q) -> { println("{r.n} {q.n}") }\n            else -> {}\n        }\n    }\n    else -> {}\n}',
    'enum_match': 'match P.e {\n    Ev.One(r) -> { println("{r.n} {r.label}") }\n    Ev.Two(n) -> { println("{n}") }\n}',
    'is': 'if P.s is Res { println("yes") }',
    'is_element': 'if P.ss[0] is Res { println("yes") }',
    'null_test': 'if P.o != null { println("yes") }',
    'argument': 'println("{size(P.inner.r)}")',
    'argument_element': 'println("{size(P.xs[1])}")',
    'argument_get': 'println("{size(P.xs.get(1))}")',
    'argument_array': 'println("{size(P.fx[1])}")',
    'argument_shape': 'println("{area(P.s)} {area(P.ss[0])}")',
    'argument_converted': 'println("{area(P.inner.r)}")',
    'argument_optional': 'println("{maybe(P.o)} {maybe(P.inner.r)}")',
    'argument_enum': 'println("{payload(P.e)}")',
    'argument_list': 'println("{count(P.ss)} {texts(P.inner.items)}")',
    'argument_object': 'println("{inner(P.os[0])}")',
    'argument_numbers': 'println("{second(P.inner.nums)}")',
    'argument_map_value': 'println("{size(P.m.get("k"))} {P.m.get("k").n}")',
    'argument_two': 'println("{same(P.xs[0], P.xs[1])}")',
    'argument_method': 'println("{Taker().take(P.inner.r)}")',
    'argument_var': 'bump(P.inner.r)\nprintln("done")',
    'receiver': 'println("{P.inner.r.size()} {P.s.area()} {P.ss[0].area()} {P.xs.len()}")',
    'read_number': 'println("{P.inner.r.n} {P.os[0].r.n} {P.inner.nums[2]}")',
    'read_string': 'println("{P.inner.r.label} {P.inner.items[1]}")',
    'read_compared': 'if P.inner.r.label == name(11) and P.xs[0].n == 7 { println("yes") }',
    'read_condition': 'var i = 0\nwhile i < 3 and (i == 1 or size(P.inner.r) > 0) { i = i + 1 }\nprintln("{i}")',
    'read_child': 'println("{P.child.r.n} {size(P.child.r)}")',
    'bind_string': 'val c = P.inner.r.label\nprintln(c)',
    'bind_child': 'val c = P.child\nprintln(c.r.label)',
    'bind_numbers': 'val c = P.inner.nums\nprintln("{c[0]}")',
    'bind_list_copy': 'val c = P.inner.items.copy()\nprintln("{c.len()}")',
    'push_string': 'var t = ["a"]\nt.push(P.inner.r.label)\nprintln("{t.len()}")',
    'call_field': 'println("{P.f(3)}")',
    'for_list': 'for x in P.xs { println(x.label) }',
    'for_array': 'for x in P.fx { println(x.label) }',
    'for_shapes': 'for x in P.ss { println("{x.area()}") }',
    'for_objects': 'for x in P.os {\n    for s in x.items { println("{x.r.n} {s}") }\n}',
    'for_strings': 'for s in P.inner.items { println(s) }',
    'for_numbers': 'for n in P.inner.nums { println("{n}") }',
    'for_map': 'for (k, v) in P.m { println("{k} {v.n}") }',
    'for_row': 'for x in P.grid[1] { println("{x.n}") }',
    'for_view': 'for s in P.inner.items[0..1] { println(s) }',
    'for_nested': 'for x in P.xs {\n    for y in P.xs { println("{x.n} {y.n}") }\n}',
    'for_left': 'for x in P.xs {\n    if x.n == 7 { continue }\n    break\n}',
    'stage_each': 'P.xs.forEach(func(r: Res) { println("{r.n}") })',
    'stage_map': 'val q = P.xs.map(func(r: Res) -> Int { return r.n })\nprintln("{q.len()}")',
    'defer': 'defer println("last {P.inner.r.n} {size(P.inner.r)}")\nprintln("first")',
    'return_string': ('String', 'return P.inner.r.label'),
    'return_number': ('Int', 'return P.inner.r.n'),
    'return_tests': ('Bool', 'return P.o != null and (P.s is Res)'),
    'return_in_for': ('Int', 'for x in P.xs {\n    if x.n == 7 { return x.n }\n}\nreturn 0'),
    'return_in_match': ('Int', 'match P.s {\n    Res(r) -> { return r.n }\n    else -> { return 0 }\n}'),
    'return_in_enum_match': ('String', 'match P.e {\n    Ev.One(r) -> { return r.label }\n    Ev.Two(n) -> { return "x" }\n}'),
    'try_argument': ('Result[Int, Bad]', 'return Result.Ok(add(P.inner.r, try good(1)))'),
    'try_argument_fails': ('Result[Int, Bad]', 'return Result.Ok(add(P.inner.r, try fails(1)))'),
    'try_string': ('Result[Int, Bad]', 'return Result.Ok(adds(P.inner.r.label, try good(1)))'),
    'try_index': ('Result[Int, Bad]', 'return Result.Ok(P.xs[try good(1)].n)'),
    'try_index_fails': ('Result[Int, Bad]', 'return Result.Ok(P.xs[try fails(1)].n)'),
}

# What a function value does to the object while the part is in use.
CHANGES = {
    'part': 'gs.inner.r = Res(60)',
    'whole': 'gs.inner = Inner(61)',
    'shape': 'gs.s = Square(62)',
    'element': 'gs.xs[0] = Res(63)',
    'clear': 'gs.xs = []',
    'grow': 'gs.xs.push(Res(64))',
    'handle': 'gs = shared Store()',
    'shape_element': 'gs.ss[0] = Square(65)',
    'field': 'gs.inner.r.label = name(66)',
    'array': 'gs.fx[1] = Res(67)',
}
CHANGED = {
    'argument': 'println("{run(P.inner.r, change)}")',
    'argument_element': 'println("{run(P.xs[0], change)}")',
    'argument_shape': 'println("{run_shape(P.s, change)}")',
    'argument_shape_element': 'println("{run_shape(P.ss[0], change)}")',
    'argument_converted': 'println("{run_shape(P.inner.r, change)}")',
    'argument_list': 'println("{run_list(P.xs, change)}")',
    'argument_object': 'println("{run_inner(P.inner, change)}")',
    'later_operand': 'println("{add(P.inner.r, then(change, 1))}")',
    'later_operand_string': 'println("{adds(P.inner.r.label, then(change, 1))}")',
    'for_list': 'for x in P.xs {\n    change()\n    println("{x.n} {x.label}")\n}',
    'for_array': 'for x in P.fx {\n    change()\n    println("{x.n} {x.label}")\n}',
    'for_shapes': 'for x in P.ss {\n    change()\n    println("{x.area()}")\n}',
    'type_match': 'match P.s {\n    Res(r) -> {\n        change()\n        println("{r.n} {r.label}")\n    }\n    else -> { println("else") }\n}',
    'type_match_element': 'match P.ss[0] {\n    Res(r) -> {\n        change()\n        println("{r.n} {r.label}")\n    }\n    else -> { println("else") }\n}',
}

DECLS = {'copy': 'object', 'nocopy': 'nocopy object'}

# Cells where one program is accepted and its twin is not: a String or a
# value that can be copied, read before a later `try` out of an object
# behind a handle a call made, is a copy that waits; read out of a named
# handle it is E0347, since the tried call may change it.
REJECTED = {
    ('copy', 'try_argument'), ('copy', 'try_argument_fails'),
    ('copy', 'try_string'), ('nocopy', 'try_string'),
}


def held(way, use):
    """(issue, how it ends) for a cell an open issue holds."""
    if use == 'for_view':
        # A view of a list of the object is made of a copy of the list,
        # which nothing releases.
        return ('#2705', 'leak')
    return None


def matrix():
    cells = []
    for decl in DECLS:
        for way in WAYS:
            for use in USES:
                cells.append(('%s-%s-%s' % (decl, way, use), decl, way, use, None))
        for use in CHANGED:
            for change in CHANGES:
                cells.append(('%s-call-%s-%s' % (decl, use, change), decl, 'call', use, change))
    return cells


def program(decl, way, use, change, named):
    before, handle = WAYS[way]
    place = lambda text: re.sub(r'\bP\.', ('h' if named else handle) + '.', text)
    src = HEAD.replace('@DECL', DECLS[decl])
    lines = [before] if before else []
    bind = ['val h = ' + handle] if named else []
    if change:
        lines.append('val change = func() { %s }' % CHANGES[change])
        lines += bind + place(CHANGED[use]).split('\n')
    elif isinstance(USES[use], tuple):
        result, body = USES[use]
        src += 'func used() -> %s {\n' % result
        src += ''.join('    %s\n' % l for l in bind + place(body).split('\n')) + '}\n'
        lines.append('println("{used().is_ok()}")' if result.startswith('Result') else 'println("{used()}")')
    else:
        lines += bind + place(USES[use]).split('\n')
    return src + 'func main() {\n' + ''.join('    %s\n' % l for l in lines) + '    println("end")\n}\n'


def run(cmd, cwd, timeout=600):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


End = collections.namedtuple('End', 'kind detail lines drops')


def outcome(ironc, valgrind, d, stem, src):
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'build', '--borrow-check=off', stem + '.iron', '-o', stem], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return End('rejected' if found else 'no-build', ','.join(found) or (o + e)[-300:], [], None)
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', '--leak-check=full',
                    '--errors-for-leak-kinds=definite', './' + stem], d)
    lines = o.split('\n')[:-1]
    drops = collections.Counter(l for l in lines if l.startswith('drop'))
    lines = [l for l in lines if not l.startswith('drop')]
    if re.search(r'Invalid (read|write|free)|uninitialised', e):
        return End('invalid', '', lines, drops)
    stop = re.search(r'^iron: (.*)$', e, re.M)
    if stop:
        return End('stop', re.sub(r'\d+', 'N', stop.group(1)), lines, None)
    if 'definitely lost' in e:
        return End('leak', '', lines, drops)
    if rc != 0:
        return End('rc=%d' % rc, e[-200:], lines, drops)
    return End('clean', '', lines, drops)


def differs(end, twin, way, decl, use):
    """What is wrong with a program that ends as `end`, or None."""
    if (end.kind == 'rejected') != (twin.kind == 'rejected'):
        if (decl, use) in REJECTED and end.kind == 'clean':
            return None
        return 'ends %s %s, the twin %s %s' % (end.kind, end.detail, twin.kind, twin.detail)
    if end.kind not in ('clean', 'stop', 'rejected'):
        return 'ends %s %s' % (end.kind, end.detail)
    if end[:3] != twin[:3]:
        return 'ends %s, the twin %s' % (end[:3], twin[:3])
    if end.drops == twin.drops:
        return None
    if way == 'fresh' and not twin.drops - end.drops:
        # Each new object drops each of its parts once.
        more = end.drops - twin.drops
        times = set(more[l] for l in twin.drops)
        if len(times) == 1 and set(more) == set(twin.drops):
            return None
    return 'drops %s more and %s less than the twin' % (dict(end.drops - twin.drops),
                                                        dict(twin.drops - end.drops))


def one(args):
    ironc, work, valgrind, (name, decl, way, use, change) = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    twin = outcome(ironc, valgrind, d, 'twin', program(decl, way, use, change, True))
    end = outcome(ironc, valgrind, d, 'part', program(decl, way, use, change, False))
    problems = []
    if twin.kind not in ('clean', 'stop', 'rejected'):
        problems.append('the twin ends %s %s' % (twin.kind, twin.detail))
    wrong = differs(end, twin, way, decl, use)
    kind = end.kind
    issue = held(way, use)
    if issue:
        if end.kind != issue[1]:
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end.kind))
        kind = 'held by ' + issue[0]
    elif wrong:
        problems.append(wrong)
    if not problems:
        shutil.rmtree(d, ignore_errors=True)
    return name, problems, kind


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, None, 1
    listing = expect_open = verdicts = False
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a in ('-j', '--only', '--stride'):
            v = argv[i + 1]
            i += 1
            if a == '-j':
                jobs = int(v)
            elif a == '--only':
                only = v
            else:
                stride = int(v)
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
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('call_handle_part_matrix SKIPPED (no valgrind)')
        return 0
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    tally = collections.Counter()
    failed = 0
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for name, problems, kind in pool.map(one, [(ironc, work, valgrind, c) for c in cells]):
            tally[kind] += 1
            if verdicts:
                print('%s: %s' % (name, kind))
            for p in problems:
                failed += 1
                print('%s %s: %s' % ('OPEN' if expect_open else 'FAIL', name, p))
    print('%d programs: %s; %d %s' % (len(cells), ', '.join('%d %s' % (n, k) for k, n in sorted(tally.items())),
                                      failed, 'open' if expect_open else 'failed'))
    if failed and not expect_open:
        return 1
    print('call_handle_part_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
