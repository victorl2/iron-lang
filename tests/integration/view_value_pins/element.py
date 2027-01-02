#!/usr/bin/env python3
"""An element that is given to a call through a view, while a function value
changes the list (#3214).

`show(v[0], f)` in a function that is itself run as a function value: no call
names both the view and the change, so nothing is refused, and `v` is not read
after the call. The callee reads through the address it was given. A cell is a
list, a way to give a call the element where it is, and a change. A change
that frees the element or puts another one in its place stops the program; any
other leaves the call with the element it was given. The cells of one
list are one program: each runs by itself, and those that go on once more in one
process under valgrind, where there is one.
The programs are built with the borrow checker off: `on` refuses a function
value that is given to one read out of storage, and the stop is what a build
without it has.

Usage: element.py IRONC [--jobs N] [--only TEXT]
"""
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

STOPS = ('value changed while a view of it is in use',
         # An interface value in the element is the receiver, which has a stop of
         # its own.
         'an interface value was replaced while one of its methods',
         'a part of a value that is in use was released',
         # The array in an element of a bounded vector is found from the vector.
         'an element left its bounded vector', 'an element moved in its bounded vector',
         # And the one in an element of an array from the array (#3153).
         'array reversed or sorted while a call that uses one of its elements is running')

PRELUDE = '''object In {
    var name: String
    init(name: String) { self.name = name }
}
interface Shape {
    func say(f: func() -> Void)
}
object Square impl Shape {
    var tag: String
    init(tag: String) { self.tag = tag }
    func say(f: func() -> Void) {
        f()
        println(self.tag)
    }
}
object Dot impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    func say(f: func() -> Void) { f() }
}
KINDobject P {
    var tag: String
    var n: Int
    var inn: In
    var two: [In; 2]
    var items: [Int]
    var opt: In?
    var shape: Shape
    init(tag: String, n: Int) {
        self.tag = tag
        self.n = n
        self.inn = In(tag)
        self.two = [In(tag), In("z")]
        self.items = [n]
        self.opt = In(tag)
        self.shape = Square(tag)
    }
    func say(f: func() -> Void) {
        f()
        println(self.tag)
    }
    readonly func name(k: Int) -> String { return self.tag }
    readonly func run(f: func() -> Void) -> String {
        f()
        return self.tag
    }
    func at(k: Int) { println(self.tag) }
}
val LONG = " and a text that is long enough to be kept on the heap"
var ps: LIST = [P("one" + LONG, 1), P("two" + LONG, 2), P("three" + LONG, 3)]
var ns: NUMBERS = [3, 1, 2]
var bs: BYTES = [3, 1, 2]
var other: [Int] = []
func turned(f: func() -> Void) -> Int {
    f()
    return 1
}
func by_pointer(p: *P, f: func() -> Void) {
    f()
    println(p.tag)
}
func by_var(var p: P, f: func() -> Void) {
    f()
    println(p.tag)
}
func handed_on(p: *P, f: func() -> Void) { by_pointer(p, f) }
func part(p: *In, f: func() -> Void) {
    f()
    println(p.name)
}
func add(var n: Int, f: func() -> Void) {
    f()
    n += 10
    println("{n}")
}
func add_byte(var n: UInt8, f: func() -> Void) {
    f()
    n += UInt8(10)
    println("{n}")
}
func by_value(p: P, f: func() -> Void) {
    f()
    println(p.tag)
}
func value_later(p: P, k: Int) { println(p.tag) }
func optional(var p: In?, f: func() -> Void) {
    f()
    if p != null { println(p.name) }
}
func grown(var l: [Int], f: func() -> Void) {
    f()
    l.push(0)
    println("{l[0]}")
}
func pointer_later(p: *P, k: Int) { println(p.tag) }
func var_later(var p: P, k: Int) { println(p.tag) }
func add_later(var n: Int, k: Int) {
    n += 10
    println("{n}")
}
func reset() {
    ps = [P("one" + LONG, 1), P("two" + LONG, 2), P("three" + LONG, 3)]
    ns = [3, 1, 2]
    bs = [UInt8(3), UInt8(1), UInt8(2)]
}
GO
func main(args: [String]) {
    val uses: [func(func() -> Void) -> Void] = [ALLUSES]
    val changes: [func() -> Void] = [ALLCHANGES]
    var i = 0
    while i + 1 < args.len() {
        reset()
        println("== {i}")
        uses[args[i].to_int_or(0)](changes[args[i + 1].to_int_or(0)])
        i += 2
    }
    println("end")
}
'''

# The type of the lists, and the changes it has.
FIXED = ['quiet', 'reverse', 'assign', 'element']
BOUNDED = FIXED + ['shorter', 'pop', 'remove_first', 'remove_last', 'insert_first', 'clear']
LISTS = {
    'list': ('', '[P]', '[Int]', '[UInt8]', BOUNDED + ['grow', 'sort_by', 'sort_by_same', 'elsewhere']),
    'nocopy': ('nocopy ', '[P]', '[Int]', '[UInt8]', BOUNDED + ['grow', 'sort_by', 'sort_by_same']),
    'bounded': ('', '[P; <=4]', '[Int; <=4]', '[UInt8; <=4]', BOUNDED),
    'fixed': ('', '[P; 3]', '[Int; 3]', '[UInt8; 3]', FIXED),
}
CHANGES = {
    'quiet': '',
    'elsewhere': 'other = [1, 2]',
    'reverse': 'ps.reverse()\n    ns.reverse()\n    bs.reverse()',
    'sort_by': 'ps.sort_by(func(p: P) -> Int { return 0 - p.n })\n    ns.sort_by(func(n: Int) -> Int { return n })\n'
               '    bs.sort_by(func(n: UInt8) -> Int { return Int(n) })',
    'sort_by_same': 'ps.sort_by(func(p: P) -> Int { return 0 })\n    ns.sort_by(func(n: Int) -> Int { return 0 })\n'
                    '    bs.sort_by(func(n: UInt8) -> Int { return 0 })',
    'assign': 'ps = [P("new", 7), P("new", 8), P("new", 9)]\n    ns = [7, 8, 9]\n    bs = [UInt8(7), UInt8(8), UInt8(9)]',
    'shorter': 'ps = [P("new", 7)]\n    ns = [7]\n    bs = [UInt8(7)]',
    'element': 'ps[2] = P("new", 7)\n    ns[2] = 7\n    bs[2] = UInt8(7)',
    'pop': 'val _a = ps.pop()\n    val _b = ns.pop()\n    val _c = bs.pop()',
    'remove_first': 'val _a = ps.remove(0)\n    val _b = ns.remove(0)\n    val _c = bs.remove(0)',
    'remove_last': 'val _a = ps.remove(2)\n    val _b = ns.remove(2)\n    val _c = bs.remove(2)',
    'insert_first': 'ps.insert(0, P("new", 7))\n    ns.insert(0, 7)\n    bs.insert(0, UInt8(7))',
    'clear': 'ps.clear()\n    ns.clear()\n    bs.clear()',
    'grow': 'for i in range(300) {\n        ps.push(P("new", 7))\n        ns.push(7)\n        bs.push(UInt8(7))\n    }',
}
# What each change does to the element AT of the three.
def ends(change, lk, at, uk):
    if change in ('pop', 'remove_last') and uk in ('loop', 'parameter'):
        return True             # the next round may read the view, or the caller holds it
    if change in ('assign', 'shorter') and uk == 'loop':
        return lk != 'fixed'    # and as it was, where its elements own memory
    if (change in ('assign', 'shorter') or (change == 'element' and at == 2)) and uk in REPLACED_STOPS:
        return True
    if change == 'assign':
        # The values of an array that keeps its elements in itself are
        # assigned where they are: the call reads the new one.
        return lk in ('list', 'nocopy')
    if change == 'shorter':
        return lk == 'nocopy' or lk == 'list' or at > 0
    if change == 'reverse':
        return at != 1
    if change in ('pop', 'remove_last'):
        return at == 2
    return change in ('remove_first', 'insert_first', 'clear', 'grow', 'sort_by')

# The body of `go`, and what the callee prints: the text or the number of the
# element, or that number and ten.
USES = {
    'pointer': ('val v = ps.view()\n    by_pointer(v[AT], f)', 'tag'),
    'handed_on': ('val v = ps.view()\n    handed_on(v[AT], f)', 'tag'),
    'slice': ('val v = ps.view().slice(1, 3)\n    by_pointer(v[AT - 1], f)', 'tag'),
    'var': ('var v = ps.view_mut()\n    by_var(v[AT], f)', 'tag'),
    'field': ('val v = ps.view()\n    part(v[AT].inn, f)', 'tag'),
    'array_in_it': ('val v = ps.view()\n    part(v[AT].two[0], f)', 'tag'),
    'receiver': ('var v = ps.view_mut()\n    v[AT].say(f)', 'tag'),
    'number': ('var v = ps.view_mut()\n    add(v[AT].n, f)', 'n+10'),
    'numbers': ('var v = ns.view_mut()\n    add(v[AT], f)', 'ns+10'),
    'bytes': ('var v = bs.view_mut()\n    add_byte(v[AT], f)', 'ns+10'),
    'branch': ('val v = ps.view()\n    if ns.len() > 0 { by_pointer(v[AT], f) } else { println("none") }', 'tag'),
    'loop': ('val v = ps.view()\n    for i in range(1) { by_pointer(v[i + AT], f) }', 'tag'),
    'later': ('val v = ps.view()\n    pointer_later(v[AT], turned(f))', 'tag'),
    'var_later': ('var v = ps.view_mut()\n    var_later(v[AT], turned(f))', 'tag'),
    'receiver_later': ('var v = ps.view_mut()\n    v[AT].at(turned(f))', 'tag'),
    'numbers_later': ('var v = ns.view_mut()\n    add_later(v[AT], turned(f))', 'ns+10'),
    'optional': ('var v = ps.view_mut()\n    optional(v[AT].opt, f)', 'tag'),
    'list_in_it': ('var v = ps.view_mut()\n    grown(v[AT].items, f)', 'n'),
    'interface_in_it': ('var v = ps.view_mut()\n    v[AT].shape.say(f)', 'tag'),
    'value': ('val v = ps.view()\n    by_value(v[AT], f)', 'tag'),
    'value_later': ('val v = ps.view()\n    value_later(v[AT], turned(f))', 'tag'),
    'readonly': ('val v = ps.view()\n    println(v[AT].run(f))', 'tag'),
    'readonly_later': ('val v = ps.view()\n    println(v[AT].name(turned(f)))', 'tag'),
    'push_later': ('var v = ps.view_mut()\n    v[AT].items.push(turned(f))\n    println("{ps[AT].n}")', 'n'),
}
NEVER_COPIED = {'value', 'value_later', 'readonly', 'readonly_later'}
# A value that is replaced under its own method, or under a call that has it
# by value and never copies it: these stop by the name of the list as well.
REPLACED_STOPS = {'interface_in_it', 'value', 'value_later'}
TAGS = ['one', 'two', 'three']
LONG = ' and a text that is long enough to be kept on the heap'


def printed(what, change, at):
    new = change in ('assign', 'shorter') or (change == 'element' and at == 2)
    if what == 'tag':
        return 'new' if new else TAGS[at] + LONG
    base = [3, 1, 2][at] if what.startswith('ns') else at + 1
    if new:
        base = 7 + (at if change == 'assign' else 0)
    return str(base + (10 if what.endswith('+10') else 0))


# The same where a running task makes the change, while the call waits for its
# message. No function value runs, and the view is not read again: the task
# pin of a view (#3004) lasts until the call has returned.
TASK_USES = {
    'pointer': ('val v = ps.view()\n    task_pointer(v[AT])', 'tag'),
    'var': ('var v = ps.view_mut()\n    task_var(v[AT])', 'tag'),
    'receiver': ('var v = ps.view_mut()\n    v[AT].task_say()', 'tag'),
    'numbers': ('var v = ns.view_mut()\n    task_add(v[AT])', 'ns+10'),
    'later': ('val v = ps.view()\n    pointer_later(v[AT], task_wait())', 'tag'),
    'parameter': ('task_given(ps.view())', 'tag'),
}
TASK_CHANGES = ['quiet', 'reverse', 'assign', 'pop', 'remove_first']
TASK_TEXT = '''val ready = Channel[Int](1)
val done = Channel[Int](1)
var hs: [Task[Int]] = []
var chosen = 0
func task_job() -> Int {
    val _r = ready.recv()
    JOBS
    done.send(1)
    return 1
}
func task_wait() -> Int {
    ready.send(1)
    val _d = done.recv()
    return 1
}
func task_pointer(p: *P) {
    val _w = task_wait()
    println(p.tag)
}
func task_var(var p: P) {
    val _w = task_wait()
    println(p.tag)
}
func task_add(var n: Int) {
    val _w = task_wait()
    n += 10
    println("{n}")
}
'''


def task_program():
    goes = [(uk, at) for uk in TASK_USES for at in (0, 1, 2)]
    _, ty, numbers, small, _ = LISTS['list']
    text = ''.join(f'func change_{c}() {{\n    {CHANGES[c]}\n}}\n' for c in TASK_CHANGES)
    text += TASK_TEXT.replace('JOBS', '\n    '.join(f'if chosen == {i} {{ change_{c}() }}'
                                                    for i, c in enumerate(TASK_CHANGES)))
    for i, (uk, at) in enumerate(goes):
        if uk == 'parameter':
            text += f'func given_{i}(v: View[P]) {{ task_pointer(v[{at}]) }}\n'
        use = TASK_USES[uk][0].replace('AT', str(at)).replace('task_given', f'given_{i}')
        text += f'func go_{i}() {{\n    {use}\n}}\n'
    calls = '\n    '.join(f'if use == {i} {{ go_{i}() }}' for i in range(len(goes)))
    text = PRELUDE[:PRELUDE.index('GO\n')] + text + '''func main(args: [String]) {
    val use = args[0].to_int_or(0)
    chosen = args[1].to_int_or(0)
    println("== 0")
    var h = spawn("job") { return task_job() }
    hs.push(h.take())
    ''' + calls + '\n    println("end")\n}\n'
    for name, by in (('KIND', ''), ('LIST', ty), ('NUMBERS', numbers), ('BYTES', small)):
        text = text.replace(name, by)
    return text.replace('    func at(k: Int)', '''    func task_say() {
        val _w = task_wait()
        println(self.tag)
    }
    func at(k: Int)''')


def task_cells():
    goes = [(uk, at) for uk in TASK_USES for at in (0, 1, 2)]
    for ci, change in enumerate(TASK_CHANGES):
        for ui, (uk, at) in enumerate(goes):
            want = None if ends(change, 'list', at, uk) else printed(TASK_USES[uk][1], change, at)
            yield f'task/{change}/{uk}/{at}', ui, ci, want


def cells(lk):
    """Each cell of a list: its key, the place of its use and of its change in
    the program, and what the call prints, None for one that stops."""
    if lk == 'task':
        yield from task_cells()
        return
    changes = LISTS[lk][4]
    for ci, change in enumerate(changes):
        for ui, (uk, at) in enumerate(uses(lk)):
            want = None if ends(change, lk, at, uk) else printed(USES[uk][1], change, at)
            yield f'{lk}/{change}/{uk}/{at}', ui, ci, want


def uses(lk):
    for uk in USES:
        for at in (0, 1, 2):
            # A slice starts at the second element, and only an element that is
            # never copied is lent by value.
            if not (uk == 'slice' and at == 0 or uk in NEVER_COPIED and lk != 'nocopy'):
                yield uk, at


def program(lk):
    prelude = PRELUDE
    kind, ty, numbers, small, changes = LISTS[lk]
    goes = list(uses(lk))
    text = ''.join(f'func change_{c}() {{\n    {CHANGES[c]}\n}}\n' for c in changes)
    text += ''.join(f'func go_{i}(f: func() -> Void) {{\n    {USES[uk][0].replace("AT", str(at))}\n}}\n'
                    for i, (uk, at) in enumerate(goes))
    for name, by in (('KIND', kind), ('LIST', ty), ('NUMBERS', numbers), ('BYTES', small), ('GO\n', text),
                     ('ALLUSES', ', '.join(f'go_{i}' for i in range(len(goes)))),
                     ('ALLCHANGES', ', '.join('change_' + c for c in changes))):
        prelude = prelude.replace(name, by)
    return prelude


def run(cmd, work):
    return subprocess.run(cmd, cwd=work, stdin=subprocess.DEVNULL, text=True, errors='replace', stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=dict(os.environ, IRON_OFFLINE='1'))


def build(ironc, work, lk):
    path = os.path.join(work, lk + '.iron')
    with open(path, 'w') as f:
        f.write(task_program() if lk == 'task' else program(lk))
    p = run([ironc, 'build', '--borrow-check=off', path, '-o', path[:-5]], work)
    return lk, (p.stdout + p.stderr if p.returncode else '')


def run_cell(work, lk, cell):
    """One cell in a process of its own."""
    key, ui, ci, want = cell
    p = run([os.path.join(work, lk), str(ui), str(ci)], work)
    lines = p.stdout.split('\n')
    if want is None:
        if lines != ['== 0', ''] or not any(s in p.stderr for s in STOPS):
            return f'{key}: did not stop: exit {p.returncode}, printed {p.stdout!r}\n{p.stderr[:300]}'
    elif p.returncode or lines != ['== 0', want, 'end', '']:
        return f'{key}: exit {p.returncode}, printed {p.stdout!r}, expected {want!r}\n{p.stderr[:300]}'
    return None


def run_all(work, lk, todo):
    """The cells that go on, one after the other in one process under valgrind."""
    args = [str(n) for _, ui, ci, _ in todo for n in (ui, ci)]
    p = run(['valgrind', '-q', os.path.join(work, lk), *args], work)
    want = [w for i, c in enumerate(todo) for w in (f'== {2 * i}', c[3])] + ['end', '']
    if p.returncode or p.stdout.split('\n') != want or 'Invalid' in p.stderr or 'ninitialised' in p.stderr:
        last = p.stdout.count('== ') - 1
        return f'{lk}: the cells that go on, under valgrind: exit {p.returncode} at {todo[last][0]}\n{p.stderr[:900]}'
    return None


def main(argv):
    ironc = os.path.abspath(argv[1])
    opt = {'--jobs': '4', '--only': ''}
    rest = argv[2:]
    while rest:
        a = rest.pop(0)
        if a not in opt:
            sys.exit('unknown argument: ' + a)
        opt[a] = rest.pop(0)
    todo = {lk: [c for c in cells(lk) if opt['--only'] in c[0]] for lk in [*LISTS, 'task']}
    todo = {lk: cs for lk, cs in todo.items() if cs}
    bad = []
    with tempfile.TemporaryDirectory() as work, ThreadPoolExecutor(int(opt['--jobs'])) as pool:
        for lk, why in pool.map(lambda lk: build(ironc, work, lk), todo):
            if why:
                print(f'FAIL {lk}: does not build:\n{why}')
                bad.append(lk)
        jobs = []
        for lk, cs in todo.items():
            if lk in bad:
                continue
            goes = [c for c in cs if c[3] is not None]
            # (The programs with a task run one cell each.)
            if goes and lk != 'task' and shutil.which('valgrind'):
                jobs.append(pool.submit(run_all, work, lk, goes))
            jobs += [pool.submit(run_cell, work, lk, c) for c in cs]
        for why in (j.result() for j in jobs):
            if why:
                bad.append(why)
                print('FAIL ' + why)
    count = sum(map(len, todo.values()))
    stops = sum(c[3] is None for cs in todo.values() for c in cs)
    print(f'view_value_element: {count} cells, {stops} stop, {len(bad)} failed')
    return 1 if bad or not count else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
