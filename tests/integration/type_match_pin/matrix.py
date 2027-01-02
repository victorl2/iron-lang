#!/usr/bin/env python3
"""The checker reports an arm of a type match where the program stops (#2411).

A type match on a field, an element or a global of an interface type that
cannot be copied is lent the value, which is held until the match is left.
An arm that changes what the hold cannot follow stops the program. Each
program here is one change made in an arm; the table says what it does:

  stops   E0377 with the checker, and without it the program stops with a
          message of the runtime
  runs    accepted in every mode, and the program ends normally
  over    E0377 although this run ends normally: the change is right only
          for an index or a length the checker does not know
  may     accepted, and E0381 with `strict`: the change only may reach the
          place. The program may do either

The body of each arm is the same, and only one implementor is in the place,
so a cell whose change matters to one implementor says which one is matched.

  matrix.py IRONC WORKDIR [-j N] [--part I/N] [--only SUBSTRING] [--list]
"""
import argparse
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''nocopy object Token {
    var n: Int
    init(n: Int) { self.n = n }
}
interface Shape {
    readonly func area() -> Int
    func grow()
    func rename()
    func reset()
    func inner()
    func words()
    func put()
    func join()
    func write()
}
object Small impl Shape {
    var tok: Token
    init(i: Int) { self.tok = Token(i) }
    readonly func area() -> Int { return self.tok.n }
    func grow() { self.tok.n = 5 }
    func rename() { self.tok.n = 6 }
    func reset() { self.tok.n = 7 }
    func inner() { self.tok.n = 8 }
    func words() { self.tok.n = 9 }
    func put() { self.tok.n = 10 }
    func join() { self.tok.n = 11 }
    func write() { self.tok.n = 12 }
}
object Part {
    var xs: [Int]
    init() { self.xs = [1, 2] }
    func wipe() { self.xs.clear() }
}
object Big impl Shape {
    var xs: [Int]
    var part: Part
    var names: [String]
    var table: Map[Int, Int]
    var seen: Set[Int]
    var text: StringBuilder
    var k: Int
    init(i: Int) {
        self.xs = [i, i + 1, i + 2]
        self.part = Part()
        self.names = ["a name that is long enough for the heap {i}"]
        self.table = Map()
        self.table.put(1, 1)
        self.seen = Set()
        self.seen.add(1)
        self.text = StringBuilder()
        self.text.push_str("a text that is long enough for the heap")
        self.k = i
    }
    readonly func area() -> Int { return self.xs[0] + self.k }
    func grow() { for j in range(50) { self.xs.push(j) } }
    func rename() { self.k = 9 }
    func reset() { self.xs = [] }
    func inner() { self.part.xs.clear() }
    func words() { self.names[0] = "another name that is long enough for the heap {self.k}" }
    func put() { for j in range(90) { self.table.put(j, j) } }
    func join() { self.seen.clear() }
    func write() { for j in range(90) { self.text.push_str("some more text") } }
}
func make(k: Int, i: Int) -> Shape {
    if k == 0 { return Small(i) }
    return Big(i)
}
object Row {
    var sh: Shape
    init(k: Int, i: Int) { self.sh = make(k, i) }
    func swap(k: Int, i: Int) { self.sh = make(k, i) }
}
object Farm {
    var items: [Shape]
    init(k: Int) {
        self.items = []
        for i in range(3) { self.items.push(make(k, i)) }
    }
    func add() { self.items.push(Big(3)) }
    func finish(i: Int) { val gone = self.items.remove(i) }
    func wipe() { self.items.clear() }
}
interface Outer { func refill() }
object Wrap impl Outer {
    var sh: Shape
    init(k: Int) { self.sh = make(k, 1) }
    func refill() { self.sh = make(1, 5) }
}
object Bare impl Outer {
    var n: Int
    init(n: Int) { self.n = n }
    func refill() { self.n = 1 }
}
object Box2 {
    var o: Outer
    init(k: Int) { self.o = Wrap(k) }
}
var g: [Shape] = []
var hook: func() -> Void = func() {}
interface Worker { func work() }
object First impl Worker {
    var tok: Token
    var part: Part
    init() {
        self.tok = Token(1)
        self.part = Part()
    }
    func work() { self.part.wipe() }
}
object Spare {
    var xs: [Int; <= 4]
    init() { self.xs = [1] }
    func wipe() { self.xs.clear() }
}
object Second impl Worker {
    var part: Spare
    init() { self.part = Spare() }
    func work() { self.part.wipe() }
}
object Box3 {
    var p: Worker
    init(k: Int) { if k == 0 { self.p = First() } else { self.p = Second() } }
}
interface Action {
    func fire()
    func rest()
}
object Clears impl Action {
    var n: Int
    init() { self.n = 0 }
    func fire() { g.clear() }
    func rest() { self.n = 1 }
}
object Idle impl Action {
    var n: Int
    init() { self.n = 0 }
    func fire() { self.n = 1 }
    func rest() { self.n = 2 }
}
var act: Action = Idle()
object Cursor {
    var items: [Shape]
    var at: Int
    init(k: Int) {
        self.at = 0
        self.items = []
        for i in range(3) { self.items.push(make(k, i)) }
    }
    func next() { self.at += 1 }
}
func grow_at(var xs: [Shape], i: Int) { xs[i].grow() }
func wipe_g() { g.clear() }
func run(f: func() -> Void) { f() }
func wipe(var xs: [Shape]) { xs.clear() }
func add(var xs: [Shape]) { for i in range(50) { xs.push(Big(i)) } }
func grow_in(var r: Row) { r.sh.grow() }
func rename_in(var r: Row) { r.sh.rename() }
'''

LIST = 'var xs: [Shape] = []\nfor i in range(3) { xs.push(make(K, i)) }'
ROWS = 'var xs: [Row] = []\nfor i in range(3) { xs.push(Row(K, i)) }'
FARMS = 'var xs: [Farm] = []\nfor i in range(3) { xs.push(Farm(K)) }'
GLOBAL = 'for i in range(3) { g.push(make(K, i)) }'
BOUNDED = 'var xs: [Shape; <= 8] = []\nfor i in range(3) { xs.push(make(K, i)) }'
COLUMNS = 'var xs: [Row, layout: soa] = []\nfor i in range(3) { xs.push(Row(K, i)) }'
MAP = 'var m: Map[Int, Shape] = Map()\nm.put(1, make(K, 1))'
MAPROW = 'var m: Map[Int, Row] = Map()\nm.put(1, Row(K, 1))'
SHARED = 'var f = shared Farm(K)\nval h = f'
NESTED = 'var b = Box2(K)'

# (name, what is made, subject, K, the change, verdict)
CELLS = []


def cells(name, setup, subject, table, kinds=(0, 1)):
    for act, (code, verdict) in table.items():
        for k in kinds:
            v = verdict[k] if isinstance(verdict, tuple) else verdict
            if v:
                CELLS.append(('%s-%s-%d' % (name, act, k), setup, subject, k, code, v))


# A list on the way: what it may do under the match and what it may not.
ON_LIST = {
    'clear': ('xs.clear()', 'stops'),
    'new': ('xs = []', 'stops'),
    'take': ('val t = xs.take()', 'stops'),
    'push': ('for q in range(40) { xs.push(NEW) }', 'runs'),
    'insert': ('xs.insert(0, NEW)', 'runs'),
    'reverse': ('xs.reverse()', 'runs'),
    'remove': ('val t = xs.remove(0)', 'stops'),
    'remove_other': ('val t = xs.remove(1)', 'runs'),
    'insert_remove': ('xs.insert(0, NEW)\nval t = xs.remove(0)', 'runs'),
    'insert_remove_moved': ('xs.insert(0, NEW)\nval t = xs.remove(1)', 'stops'),
    'push_pop': ('xs.push(NEW)\nval t = xs.pop()', 'runs'),
    'pop': ('val t = xs.pop()', 'over'),
}
cells('element', LIST, 'xs[0]', {k: (c.replace('NEW', 'make(K, 9)'), v) for k, (c, v) in ON_LIST.items()}, (0,))
cells('get', LIST, 'xs.get(0)', {k: (c.replace('NEW', 'make(K, 9)'), v) for k, (c, v) in ON_LIST.items()}, (1,))
cells('in_element', ROWS, 'xs[0].sh', {k: (c.replace('NEW', 'Row(K, 9)'), v) for k, (c, v) in ON_LIST.items()}, (0,))
cells('outer_list', FARMS, 'xs[0].items[0]', {k: (c.replace('NEW', 'Farm(K)'), v) for k, (c, v) in ON_LIST.items()}, (1,))

cells('element', LIST, 'xs[0]', {
    'callee_clears': ('wipe(xs)', 'stops'),
    'callee_adds': ('add(xs)', 'runs'),
    'assigned': ('xs[0] = make(K, 7)', 'runs'),
    'assigned_removed': ('xs[0] = make(K, 7)\nval t = xs.remove(0)', 'runs'),
    'assigned_cleared': ('xs[0] = make(K, 7)\nxs.clear()', 'stops'),
    'assigned_maybe': ('if xs.len() > 99 { xs[0] = make(K, 7) }\nval t = xs.remove(0)', 'stops'),
    'inserted_twice': ('xs.insert(0, make(K, 9))\nxs.insert(0, make(K, 9))\nval t = xs.remove(1)', 'runs'),
    'behind_then_front': ('val t = xs.remove(1)\nval u = xs.remove(0)', 'stops'),
    'deferred': ('defer xs.clear()', 'stops'),
    'in_branch': ('if xs.len() > 99 { xs.clear() }', 'over'),
}, (1,))
cells('last', LIST, 'xs[2]', {'pop': ('val t = xs.pop()', 'stops')}, (0,))
cells('outer_list', FARMS, 'xs[0].items[0]', {
    'inner_cleared': ('xs[0].items.clear()', 'stops'),
    'other_inner_cleared': ('xs[1].items.clear()', 'runs'),
    'moved_inner_cleared': ('xs.insert(0, Farm(K))\nxs[0].items.clear()', 'runs'),
    'replaced': ('xs[0] = Farm(K)', 'stops'),
    'other_replaced': ('xs[1] = Farm(K)', 'runs'),
    'assigned_removed': ('xs[0].items[0] = make(K, 7)\nval t = xs.remove(0)', 'stops'),
}, (0,))
cells('bounded', BOUNDED, 'xs[0]', {
    'clear': ('xs.clear()', 'runs'), 'remove': ('val t = xs.remove(0)', 'stops'),
    'remove_other': ('val t = xs.remove(1)', 'runs'), 'new': ('xs = []', 'runs'),
}, (0,))
# A list in columns is held as one in rows is (#2757).
cells('columns', COLUMNS, 'xs[0].sh', {k: (c.replace('NEW', 'Row(K, 9)'), v) for k, (c, v) in ON_LIST.items()})
cells('columns', COLUMNS, 'xs[0].sh', {
    'none': ('', 'runs'), 'assigned': ('xs[0] = Row(K, 7)', 'runs'),
    'assigned_removed': ('xs[0] = Row(K, 7)\nval t = xs.remove(0)', 'runs'),
    'inserted_twice': ('xs.insert(0, Row(K, 9))\nxs.insert(0, Row(K, 9))\nval t = xs.remove(1)', 'runs'),
    'behind_then_front': ('val t = xs.remove(1)\nval u = xs.remove(0)', 'stops'),
})
cells('global', GLOBAL, 'g[0]', {
    'clear': ('wipe_g()', 'stops'), 'lambda': ('run(func() { g.clear() })', 'stops'),
    'named': ('val f = wipe_g\nf()', 'stops'), 'lambda_adds': ('run(func() { g.push(Big(1)) })', 'runs'),
    'hook': ('hook()', 'may'),
}, (0,))
cells('handle', SHARED, 'f.items[0]', {
    'clear': ('f.items.clear()', 'stops'), 'method': ('f.wipe()', 'stops'), 'adds': ('f.add()', 'runs'),
    'finish': ('f.finish(0)', 'stops'), 'other_handle': ('h.items.clear()', 'may'),
}, (1,))
# A map on the way: any change.
ON_MAP = {
    'clear': ('m.clear()', 'stops'), 'new': ('m = Map()', 'stops'), 'remove': ('m.remove(1)', 'stops'),
    'put': ('m.put(2, NEW)', 'stops'), 'put_same': ('m.put(1, NEW)', 'stops'), 'none': ('', 'runs'),
}
cells('map', MAP, 'm.get(1)', {k: (c.replace('NEW', 'make(K, 2)'), v) for k, (c, v) in ON_MAP.items()}, (0,))
cells('in_map', MAPROW, 'm.get(1).sh', {k: (c.replace('NEW', 'Row(K, 2)'), v) for k, (c, v) in ON_MAP.items()}, (1,))
# What the value owns. `BIG` is written in the arm of Big alone.
ON_VALUE = {
    'grow': ('P.grow()', 'stops'), 'reset': ('P.reset()', 'stops'), 'inner': ('P.inner()', 'stops'),
    'put': ('P.put()', 'stops'), 'join': ('P.join()', 'stops'), 'write': ('P.write()', 'stops'),
    'rename': ('P.rename()', 'runs'), 'words': ('P.words()', 'runs'),
    'assigned': ('P = make(1, 7)', 'runs'), 'assigned_grow': ('P = make(1, 7)\nP.grow()', 'runs'),
}
for where, setup, place in (('field', 'var r = Row(K, 1)', 'r.sh'), ('element', LIST, 'xs[0]'), ('get', LIST, 'xs[0]')):
    cells(where + '_value', setup, 'xs.get(0)' if where == 'get' else place,
          {k: (c.replace('P', place), v) for k, (c, v) in ON_VALUE.items()}, (1,))
cells('field_value', 'var r = Row(K, 1)', 'r.sh', {
    'swap': ('r.swap(K, 5)', 'runs'), 'around': ('r = Row(K, 5)', 'runs'), 'take': ('val t = r.take()', 'stops'),
    'callee': ('grow_in(r)', 'stops'), 'callee_renames': ('rename_in(r)', 'may'),
}, (1,))
# The implementor of the arm owns no list: its methods change nothing held.
cells('field_small', 'var r = Row(K, 1)', 'r.sh', {
    'grow': ('r.sh.grow()', 'runs'), 'reset': ('r.sh.reset()', 'runs'), 'take': ('val t = r.take()', 'runs'),
    'callee': ('grow_in(r)', 'runs'),
}, (0,))
# A part of the binding of an arm around it: nothing parks it.
cells('nested', NESTED, 'b.o', {
    'refill': ('b.o.refill()', 'stops'), 'around': ('b.o = Bare(1)', 'runs'), 'none': ('', 'runs'),
}, (1,))

# The place was given another value, or may have been.
cells('renewed', 'var r = Row(K, 1)', 'r.sh', {
    'by_method': ('r.swap(1, 5)\nr.sh.grow()', 'may'),
}, (1,))
cells('renewed', LIST, 'xs[0]', {
    'by_set': ('xs.set(0, make(1, 7))\nxs[0].grow()', 'runs'),
}, (1,))
# Another element, or one that is not known to be another.
VARIABLE = LIST + '\nvar i = 0\nval n = i + 1'
cells('index', VARIABLE, 'xs[i]', {
    'same': ('xs[i].grow()', 'stops'), 'next': ('xs[i + 1].grow()', 'runs'),
    'remove_same': ('val t = xs.remove(i)', 'stops'), 'remove_next': ('val t = xs.remove(i + 1)', 'runs'),
    'assigned_grow': ('xs[i] = make(1, 7)\nxs[i].grow()', 'runs'),
    'moved_on': ('i += 1\nxs[i].grow()', 'may'), 'named': ('xs[n].grow()', 'may'),
    'wrapped': ('xs[(i + 1) % 3].grow()', 'may'), 'callee': ('grow_at(xs, 1)', 'may'),
}, (1,))
cells('cursor', 'var c = Cursor(K)', 'c.items[c.at]', {
    'same': ('c.items[c.at].grow()', 'stops'), 'moved_on': ('c.next()\nc.items[c.at].grow()', 'may'),
}, (1,))
# A method of one implementor is not charged with what another one does.
cells('whose', 'var b = Box3(K)', 'b.p', {
    'first': ('b.p.work()', ('stops', 'runs')),
}, (0, 1))
cells('whose', GLOBAL, 'g[0]', {'one_clears': ('act.fire()', 'may'), 'none': ('act.rest()', 'runs')}, (1,))
# The match is in a lambda or in a task.
cells('body', GLOBAL, 'g[0]', {
    'lambda': ('g.clear()', 'stops'), 'lambda_adds': ('g.push(Big(1))', 'runs'),
}, (1,))
cells('body', '', 'xs[0]', {'task': ('xs[0].grow()', 'stops'), 'task_adds': ('xs.push(make(1, 7))', 'runs')}, (1,))


def program(cell):
    name, setup, subject, k, code, verdict = cell
    body = code.replace('\n', '\n            ')
    arm = {0: 'Small', 1: 'Big'}[k]
    match = '''    match %s {
        %s(z) -> {
            %s
            println("arm")
        }
        else -> { println("other arm") }
    }
'''
    if name.startswith('nested'):
        text = '    match %s {\n        Wrap(w) -> {\n' % subject + match % ('w.sh', arm, body) + \
               '        }\n        Bare(q) -> { }\n    }\n'
    else:
        text = match % (subject, arm, body)
    if name.startswith('whose-first'):
        text = text.replace('Small(z)', 'First(z)').replace('Big(z)', 'Second(z)')
    if name.startswith('body-lambda'):
        text = '    run(func() {\n' + text + '    })\n'
    elif name.startswith('body-task'):
        text = '    val t = spawn("t") {\n    ' + LIST + '\n' + text + '    }\n    await t\n'
    text = PRELUDE + 'func main() {\n    ' + setup.replace('\n', '\n    ') + '\n' + text + '    println("done")\n}\n'
    return re.sub(r'\bK\b', str(k), text)


def call(argv, cwd):
    return subprocess.run(argv, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          errors='replace', timeout=300)


def check(ironc, work, cell):
    name, verdict = cell[0], cell[5]
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'a.iron'), 'w') as f:
        f.write(program(cell))
    for mode in ('off', 'on', 'strict'):
        r = call([ironc, 'check', '--borrow-check=' + mode, 'a.iron'], d)
        codes = sorted(set(re.findall(r'error\[(E\d{4})\]', r.stdout + r.stderr)))
        want = []
        if mode != 'off' and verdict in ('stops', 'over'):
            want = ['E0377']
        elif mode == 'strict' and verdict == 'may':
            want = ['E0381']
        if codes != want or (r.returncode != 0) != bool(want):
            return '%s: %s says %s, expected %s' % (name, mode, codes or 'nothing', want or 'nothing')
    r = call([ironc, 'build', '--no-borrow-check', 'a.iron', '-o', 'x'], d)
    if r.returncode != 0:
        return '%s: does not build: %s' % (name, (r.stdout + r.stderr)[:400])
    r = call(['./x'], d)
    os.remove(os.path.join(d, 'x'))
    if r.returncode == 0:
        if 'other arm' in r.stdout:
            return '%s: the wrong arm ran' % name
        return '%s: runs, expected a stop' % name if verdict == 'stops' else None
    if verdict in ('stops', 'may') and re.search(r'^iron: ', r.stderr, re.M):
        return None
    return '%s: fails (%d), expected %s: %s' % (name, r.returncode, verdict, r.stderr[:300])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '4')))
    ap.add_argument('--part', default='1/1')
    ap.add_argument('--only', default='')
    ap.add_argument('--list', action='store_true')
    a = ap.parse_args()
    i, n = (int(x) for x in a.part.split('/'))
    todo = [c for c in CELLS if a.only in c[0]][i - 1::n]
    if a.list:
        for c in todo:
            print(c[0], c[5])
        return 0
    if len(set(c[0] for c in CELLS)) != len(CELLS):
        print('two cells have one name')
        return 1
    ironc = os.path.abspath(a.ironc)
    with ThreadPoolExecutor(a.j) as ex:
        bad = [x for x in ex.map(lambda c: check(ironc, a.work, c), todo) if x]
    for x in bad:
        print('FAIL', x)
    count = {v: sum(c[5] == v for c in todo) for v in ('stops', 'runs', 'over', 'may')}
    print('type_match_pin: %d of %d programs as expected (%s)' % (
        len(todo) - len(bad), len(todo), ', '.join('%d %s' % (k, v) for v, k in count.items())))
    return 1 if bad or not todo else 0


if __name__ == '__main__':
    sys.exit(main())
