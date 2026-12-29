#!/usr/bin/env python3
"""The receiver of a method that is given it by value, behind a handle (#2864).

A method that does not change its receiver is given the value. Called
through a `shared` handle, a pointer or a `heap` binding, the receiver is
the object behind it, and that object is an operand of the call as a
receiver that is a variable is: it is read where the receiver is written,
and what it owns is kept while the later arguments and the method run.

This writes one program for every combination that makes sense of

  kind    what the object owns: numbers; a String; a list of numbers; a
          list of Strings beside a String; a map; an object that owns a
          list; an optional object; an interface value; an enum with a
          list in its payload; a part with a `drop` block; a `Box`
  route   how the receiver is reached: a local handle; a pointer
          parameter; a global handle; a handle in a field of a local and
          of an object behind a handle; an element of a list of handles,
          local and global; the variable of a loop over such a list; a
          handle captured by a lambda; a handle parameter; a narrowed
          optional handle; the result of a call; a value of a map; a
          field of `self` in a method; a `heap` binding
  change  what happens to the object during the call: a function value
          the method runs changes it (`after`); a later argument changes
          it (`with`); the method changes it through the global (`self`);
          the handle is replaced where it was read from, by the function
          value, by the later argument or by the method (`swap_after`,
          `swap_with`, `swap_self`); and the near misses, nothing changes
          (`none`)

and requires of each program `ironc check` accepts

  - a build without the checker makes no invalid read, write or free under valgrind;
  - it runs to its end or is stopped by the runtime with a message;
  - it ends as its twin does, the same program with the object in a
    variable, a field or an element instead of behind the handle: the same
    lines, or both stopped. (The twin of a pointer is the variable it
    points at.)
  - a program whose handle is replaced runs to its end and prints what
    the object held: the handle that was read keeps the object for the
    call;
  - a near miss runs to its end.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts]

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the keep of a receiver changes). --expect-open
is for a compiler from before #2864: a program that reads freed memory or
ends another way than its twin is counted and is no failure. --verdicts
prints how each program ends.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Handler {
    readonly func seen() -> Int
}
object Adder impl Handler {
    var log: [String]
    init(i: Int) { self.log = [name(i), name(i + 1)] }
    readonly func seen() -> Int { return self.log.len() * 100 + self.log[0].upper().len() }
}
object Tick impl Handler {
    var n: Int8
    init() { self.n = 3 }
    readonly func seen() -> Int { return Int(self.n) }
}
object Inner {
    var items: [String]
    var n: Int
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.n = i
    }
}
object Res {
    var id: Int
    var tag: String
    init(i: Int) {
        self.id = i
        self.tag = name(i)
    }
    drop { self.id = 0 - 1 }
}
enum Slot {
    Empty,
    Full([String], Int),
}
func call_it(f: func() -> Int) -> Int { return f() }
func slot_sum(s: Slot) -> Int {
    match s {
        Slot.Empty -> { return 0 }
        Slot.Full(xs, n) -> { return xs.len() * 100 + xs[0].upper().len() + n }
    }
    return 0
}
'''

# kind: (the fields and init of the object E, what `self` shows as an Int,
# {change: statements on `self`})
KINDS = {
    'numbers': ('''    var n: Int
    var m: Int
    init(i: Int) {
        self.n = i
        self.m = i + 1
    }
''', 'self.n * 10 + self.m', {'number': 'self.n += 10\n        self.m += 3'}),
    'string': ('''    var tag: String
    var n: Int
    init(i: Int) {
        self.tag = name(i)
        self.n = i
    }
''', 'self.tag.upper().len() + self.n',
        {'string': 'self.n += 10\n        self.tag = name(self.n + 1000)'}),
    'list': ('''    var prices: [Int]
    var n: Int
    init(i: Int) {
        self.prices = [i, i + 1, i + 2]
        self.n = i
    }
''', 'self.prices[0] * 1000 + self.prices.len() * 10 + self.n',
        {'grow': 'for k in range(64) { self.prices.push(k) }',
         'replace': 'self.prices = [7, 8]',
         'number': 'self.n += 5'}),
    'strings': ('''    var items: [String]
    var tag: String
    init(i: Int) {
        self.items = [name(i), name(i + 1)]
        self.tag = name(i + 2)
    }
''', 'self.items.len() * 1000 + self.items[1].upper().len() + self.tag.upper().len()',
        {'grow': 'for k in range(40) { self.items.push(name(k)) }',
         'replace': 'self.items = [name(7), name(8), name(9)]',
         'string': 'self.tag = name(1234567)'}),
    'map': ('''    var by: Map[String, String]
    var n: Int
    init(i: Int) {
        self.by = Map()
        self.by.put("k", name(i))
        self.n = i
    }
''', 'self.by.len() * 1000 + self.by.get("k").upper().len() + self.n',
        {'grow': 'for k in range(40) { self.by.put(name(k), name(k + 1)) }',
         'replace': 'self.by = Map()\n        self.by.put("k", name(31234))',
         'number': 'self.n += 5'}),
    'nested': ('''    var inner: Inner
    var n: Int
    init(i: Int) {
        self.inner = Inner(i)
        self.n = i
    }
''', 'self.inner.items.len() * 1000 + self.inner.items[1].upper().len() + self.inner.n + self.n',
        {'grow': 'for k in range(40) { self.inner.items.push(name(k)) }',
         'replace': 'self.inner = Inner(12345)',
         'number': 'self.inner.n += 5'}),
    'optional': ('''    var inner: Inner?
    var n: Int
    init(i: Int) {
        self.inner = Inner(i)
        self.n = i
    }
    readonly func inner_sum() -> Int {
        if self.inner != null { return self.inner.items[1].upper().len() }
        return 0 - 5
    }
''', 'self.inner_sum() + self.n',
        {'null': 'self.inner = null',
         'replace': 'self.inner = Inner(12345)'}),
    'interface': ('''    var h: Handler
    var n: Int
    init(i: Int) {
        self.h = Adder(i)
        self.n = i
    }
''', 'self.h.seen() * 10 + self.n',
        {'replace': 'self.h = Adder(1234567)',
         'small': 'self.h = Tick()'}),
    'enum': ('''    var slot: Slot
    var n: Int
    init(i: Int) {
        self.slot = Slot.Full([name(i), name(i + 1)], i)
        self.n = i
    }
''', 'slot_sum(self.slot) * 10 + self.n',
        {'replace': 'self.slot = Slot.Full([name(1234567)], 9)',
         'empty': 'self.slot = Slot.Empty'}),
    'drop_part': ('''    var res: Res
    var n: Int
    init(i: Int) {
        self.res = Res(i)
        self.n = i
    }
''', 'self.res.id * 1000 + self.res.tag.upper().len() + self.n',
        {'replace': 'self.res = Res(1234567)',
         'number': 'self.n += 5'}),
    'box': ('''    var cell: Box[Int]
    var n: Int
    init(i: Int) {
        self.cell = Box[Int](i)
        self.n = i
    }
''', 'self.n * 7',
        {'replace': 'self.cell = Box[Int](77)',
         'number': 'self.n += 5'}),
}

METHODS = '''    func change() { %(change)s }
    func bump() -> Int {
        self.change()
        return 0
    }
    readonly func read() -> Int { return %(show)s }
    readonly func read_after(f: func() -> Void) -> Int {
        f()
        return %(show)s
    }
    readonly func read_with(k: Int) -> Int { return %(show)s + k }
'''

# route: how the receiver is reached. `globals`: declarations at the top
# level; `setup`: statements of main; `recv`: the receiver; `again`: the
# same object written for the change; `swap`: a statement that replaces the
# handle where it was read from (None: it cannot be replaced); `wrap`: how
# main's statements are wrapped; `is_global`: a method can name it.
# Written with $H for `shared E(...)` or `E(...)`, so that the twin is the
# same text with the object where the handle was.
ROUTES = {
    'local': dict(setup='var h = $H(1)', recv='h', swap='h = $H(9)'),
    'local_val': dict(setup='val h = $H(1)', recv='h', swap=None, twin_setup='var h = $H(1)'),
    'pointer': dict(setup='var b = E(1)', recv='p', swap=None, pointer=True),
    'global': dict(globals='var gh: $T = $H(1)', recv='gh', swap='gh = $H(9)', is_global=True),
    'field': dict(globals='object Holder {\n    var h: $T\n    init() { self.h = $H(1) }\n}',
                  setup='var o = Holder()', recv='o.h', swap='o.h = $H(9)'),
    'field_behind': dict(globals='object Holder {\n    var h: $T\n    init() { self.h = $H(1) }\n}',
                         setup='val o = shared Holder()', recv='o.h', swap='o.h = $H(9)'),
    'global_field': dict(globals='object Holder {\n    var h: $T\n    init() { self.h = $H(1) }\n}\n'
                                 'var go: Holder = Holder()',
                         recv='go.h', swap='go.h = $H(9)', is_global=True),
    'element': dict(setup='var xs: [$T] = [$H(1), $H(2)]', recv='xs[0]', swap='xs[0] = $H(9)'),
    'global_element': dict(globals='var gxs: [$T] = [$H(1), $H(2)]', recv='gxs[0]',
                           swap='gxs[0] = $H(9)', is_global=True),
    'for_variable': dict(setup='var xs: [$T] = [$H(1)]', recv='x', again='xs[0]',
                         swap='xs[0] = $H(9)', loop='for x in xs'),
    'lambda': dict(setup='var h = $H(1)', recv='h', swap='h = $H(9)', in_lambda=True),
    'parameter': dict(setup='var b = shared E(1)', recv='p', swap=None, pointer=True,
                      ptype='shared E', twin_setup='var b = E(1)'),
    'narrowed': dict(setup='val oh: $T? = $H(1)', recv='oh', swap=None, block='if oh != null',
                     twin_setup='var oh = $H(1)', twin_plain=True),
    'call_result': dict(globals='var gh: $T = $H(1)\nfunc pick() -> shared E { return gh }',
                        twin_globals='var gh: $T = $H(1)',
                        recv='pick()', twin_recv='gh', swap='gh = $H(9)', is_global=True),
    # (the twin of a value of a map is a variable: `get` of a map of
    # objects hands out a copy)
    'map_value': dict(setup='var m: Map[String, $T] = Map()\n    m.put("a", $H(1))',
                      recv='m.get("a")', swap='m.put("a", $H(9))',
                      twin_setup='var b = E(1)', twin_recv='b'),
    'self_field': dict(globals='object Holder {\n    var h: $T\n    init() { self.h = $H(1) }\n'
                               '    func go() {\n        $BODY\n    }\n}',
                       setup='var o = Holder()', recv='self.h', swap='self.h = $H(9)', in_method=True),
    'heap': dict(setup='var h = heap E(1)', recv='h', swap=None, twin_setup='var h = E(1)',
                 no_handle=True),
}

CHANGES = ['after', 'with', 'self', 'swap_after', 'swap_with', 'swap_self', 'none']


def program(kind, route, how, change, twin):
    """The program, or None where the combination cannot be written."""
    fields, show, changes = KINDS[kind]
    r = ROUTES[route]
    body = changes[change]
    shared = not twin and not r.get('no_handle') and not r.get('pointer')
    H = 'shared E' if shared else 'E'
    T = 'shared E' if shared else 'E'

    def sub(s):
        return s.replace('$H', H).replace('$T', T) if s else s

    recv = r['recv']
    again = r.get('again', recv)
    swap = sub(r.get('swap'))
    is_global = r.get('is_global', False)
    if how.startswith('swap'):
        # only a handle can be replaced without ending the twin's object
        if not swap or twin:
            return None
        if kind == 'numbers':
            return None
    if how in ('self', 'swap_self') and not is_global:
        return None
    if r.get('pointer') and twin:
        recv = again = 'b'
    if r.get('twin_recv') and twin:
        recv = again = r['twin_recv']
    if r.get('loop') and twin:
        # the variable of the twin's loop would be a copy of the element:
        # the twin of a handle read out of the list is the element. (And
        # the twin of a lambda that captured the handle is the function
        # itself: a lambda bound to a name captures no value that owns a
        # list.)
        recv = again
    extra = ''
    helper = ''
    if how in ('self', 'swap_self'):
        # (a method marked readonly calls no method that changes and makes
        # no object: a function does it for it)
        extra = '    readonly func read_self() -> Int {\n        poke()\n        return %s\n    }\n' % show
        helper = 'func poke() { %s }\n' % (again + '.change()' if how == 'self' else swap)

    def call(method, arg):
        return '%s.%s(%s)' % (recv, method, arg)

    pointer = r.get('pointer') and not twin
    if how == 'after':
        expr = call('read_after', 'f' if pointer else 'func() { %s.change() }' % again)
    elif how == 'with':
        expr = call('read_with', 'k()' if pointer else '%s.bump()' % again)
    elif how == 'self':
        expr = call('read_self', '')
    elif how == 'swap_after':
        expr = call('read_after', 'func() { %s }' % swap)
    elif how == 'swap_with':
        expr = call('read_with', 'swapped()')
        if not is_global:
            # a local cannot be named by a function: a lambda replaces it
            expr = call('read_with', 'call_it(func() -> Int {\n        %s\n        return 0\n    })' % swap)
    elif how == 'swap_self':
        expr = call('read_self', '')
    else:
        expr = call('read_after', 'func() { }') + ' + ' + call('read_with', '0')

    lines = []
    setup = sub(r.get('twin_setup') if twin and r.get('twin_setup') else r.get('setup'))
    if how == 'swap_with':
        if is_global:
            helper = 'func swapped() -> Int {\n    %s\n    return 0\n}\n' % swap
    stmts = ['val got = ' + expr, 'println("got {got}")', 'println("then {%s.read()}")' % again]
    if pointer:
        # the pointer is a parameter, and what changes the object names the
        # variable it points at
        return (HEAD + 'object E {\n' + fields + METHODS % dict(change=body, show=show) + extra + '}\n' +
                'func through(p: %s, f: func() -> Void, k: func() -> Int) {\n    ' % r.get('ptype', '*E') +
                '\n    '.join(stmts) + '\n}\n' +
                'func main() {\n    println("before")\n    ' + setup +
                '\n    through(b, func() { %s }, func() -> Int { %s })\n'
                '    println("end")\n}\n' % ('b.change()' if how == 'after' else '',
                                              'return b.bump()' if how == 'with' else 'return 0'))
    if r.get('block') and not (twin and r.get('twin_plain')):
        stmts = [r['block'] + ' {\n        ' + '\n        '.join(stmts) + '\n    }']
    if r.get('in_method'):
        return (HEAD + 'object E {\n' + fields + METHODS % dict(change=body, show=show) + extra + '}\n' +
                sub(r['globals']).replace('$BODY', '\n        '.join(stmts)) + '\n' + helper +
                'func main() {\n    println("before")\n    ' + setup + '\n    o.go()\n'
                '    println("end")\n}\n')
    if r.get('loop') and not twin:
        stmts = [r['loop'] + ' {\n        ' + '\n        '.join(stmts) + '\n    }']
    if r.get('in_lambda') and not twin:
        stmts = ['val run = func() {\n        ' + '\n        '.join(stmts) + '\n    }', 'run()']
    if setup:
        lines.append(setup)
    lines += stmts
    return (HEAD + 'object E {\n' + fields + METHODS % dict(change=body, show=show) + extra + '}\n' +
            (sub(r['twin_globals'] if twin and r.get('twin_globals') else r['globals']) + '\n'
             if r.get('globals') else '') + helper +
            'func main() {\n    println("before")\n    ' + '\n    '.join(lines) +
            '\n    println("end")\n}\n')


def matrix():
    out = []
    for kind in KINDS:
        for route in ROUTES:
            for how in CHANGES:
                for change in KINDS[kind][2]:
                    if how == 'none' and change != sorted(KINDS[kind][2])[0]:
                        continue
                    if program(kind, route, how, change, False) is not None:
                        out.append(('%s-%s-%s-%s' % (kind, route, how, change),
                                    kind, route, how, change))
    return out


# Cells that wait for an open issue: (issue, how the cell ends today).
def held(kind, route, how, change):
    return None


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def outcome(ironc, d, stem, src, valgrind):
    """(how it ends, what it printed)"""
    with open(os.path.join(d, stem + '.iron'), 'w') as f:
        f.write(src)
    rc, o, e = run([ironc, 'check', '--borrow-check=off', stem + '.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc), ''
    rc, o, e = run([ironc, 'build', '--borrow-check=off', stem + '.iron', '-o', stem], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:], ''
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './' + stem], d)
    if 'Invalid read' in e or 'Invalid write' in e or 'Invalid free' in e:
        return 'invalid', o
    if rc == 0 and o.endswith('end\n'):
        return 'clean', o
    m = re.search(r'^iron: (.*)', e, re.M)
    if rc == -6 and m and o.startswith('before\n'):
        return 'stop: ' + m.group(1).strip()[:90], o
    return 'rc=%d: %s' % (rc, e.strip()[:200]), o


def one(args):
    ironc, work, name, kind, route, how, change, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    end, printed = outcome(ironc, d, 'p', program(kind, route, how, change, False), valgrind)
    problems, opens = [], []
    issue = held(kind, route, how, change)
    verdict = end
    if issue and not end.startswith('rejected'):
        if not end.startswith(issue[1]):
            problems.append('held by %s and ends %s: take it out of held()' % (issue[0], end))
        return name, problems, opens, 'held by %s: %s' % (issue[0], end[:40])
    if end == 'invalid':
        opens.append('reads freed memory')
        return name, problems, opens, verdict
    if end.startswith('rejected'):
        return name, problems, opens, verdict
    if not (end == 'clean' or end.startswith('stop: ')):
        problems.append('ends %s' % end)
        return name, problems, opens, verdict
    if how == 'none' and end != 'clean':
        problems.append('%s, a near miss' % end)
    if how.startswith('swap'):
        # what the object held: the near miss of the same route prints it
        near = program(kind, route, 'none', sorted(KINDS[kind][2])[0], False)
        nend, nprinted = outcome(ironc, d, 'n', near, valgrind)
        got = re.search(r'^got (-?\d+)', printed, re.M)
        want = re.search(r'^then (-?\d+)', nprinted, re.M)
        if end != 'clean':
            problems.append('%s, expected to run to its end' % end)
        elif not got or not want or got.group(1) != want.group(1):
            opens.append('read %s where the object held %s' % (got.group(1) if got else '?',
                                                             want.group(1) if want else '?'))
        return name, problems, opens, verdict
    twin = program(kind, route, how, change, True)
    tend, tprinted = outcome(ironc, d, 't', twin, valgrind)
    if tend == 'clean' or tend.startswith('stop: '):
        if (tend == 'clean') != (end == 'clean'):
            opens.append('ends %s, its twin %s' % (end, tend))
        elif tend == 'clean' and printed != tprinted:
            opens.append('prints %s, its twin %s' % (printed.split('\n')[1:3], tprinted.split('\n')[1:3]))
        verdict = end + (' (as the twin)' if not opens else '')
    else:
        problems.append('its twin ends %s' % tend)
    return name, problems, opens, verdict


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
        print('receiver_behind_handle_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
    bad = n_open = 0
    tally = {}
    for name, problems, opens, verdict in results:
        key = verdict.split(':')[0].split(' (')[0]
        tally[key] = tally.get(key, 0) + 1
        if verdicts:
            print('%-52s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d programs: %s; %d open, %d failed' % (
        len(results), ', '.join('%d %s' % (v, k) for k, v in sorted(tally.items())), n_open, bad))
    if bad:
        return 1
    print('receiver_behind_handle_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
