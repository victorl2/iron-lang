#!/usr/bin/env python3
"""An element lent to a pointer parameter is held while the later arguments run (#2791).

The address of an element of a growable list given to a `*T` or `?*T`
parameter is taken when the argument is evaluated; the call pins the list
when it is made (manual 6.4). An argument after it that changed the list
ran in between: the callee was given an address in the buffer the list had
left and read freed memory in a build without the checker. The list is now pinned from
the argument to the call, as it is for a `var` argument (#2008), and the
later argument that changes it stops the program.

This writes one program for every combination that makes sense of

  place    what is lent: an element of a global list, of a list in a
           field, in a list, behind a shared handle, of a list laid out in
           columns, of numbers, of interface values, of a local list; a
           field of an element, a field of an object in an element, an
           element of an array of fixed size in an element
  callee   who takes the pointer: a function, a method, a method of a
           generic object, a method behind an interface, a static method,
           a lambda, a function value, an `init`
  operand  what the argument after the element does: grows the list,
           clears it, pops from it, assigns it; the same inside another
           call and through a function value; and the near misses: it
           changes nothing, it grows another list, the change is made by
           the argument before the element, it replaces the shared handle
           the list is behind (the call keeps the object)
  kind     `*T` or `?*T`

and requires

  - `ironc check` accepts the program;
  - a build without the checker makes no invalid read or write under valgrind;
  - with an operand that changes the list the program stops: `list
    changed while a pointer to one of its elements is in use`;
  - a near miss runs to its end, and prints the same with `*T` and `?*T`.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--build-flag FLAG]...

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the hold of an operand changes). --expect-open
is for a compiler from before #2791: a program that reads freed memory,
runs on or stops for another reason where it must stop at the pin is
counted and is no failure. --build-flag
gives `ironc build` a flag (--release, --no-optimize, --debug).
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

BUILD_FLAGS = []
PIN = 'list changed while a pointer to one of its elements is in use'

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
interface Shape { readonly func label() -> String }
object Circle impl Shape {
    val tag: String
    readonly func label() -> String { return self.tag }
}
object Inner {
    var note: String
    init(i: Int) { self.note = name(i + 50) }
}
object Holder {
    var note: String
    var n: Int
    var inner: Inner
    var fixed: [Int; 3]
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
        self.inner = Inner(i)
        self.fixed = [i, i + 1, i + 2]
    }
}
object Cell {
    var note: String
    var n: Int
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
    }
}
object Shelf {
    var items: [Holder]
    init() { self.items = [Holder(1), Holder(2)] }
}

var xs: [Holder] = [Holder(1), Holder(2)]
var xss: [[Holder]] = [[Holder(1), Holder(2)], [Holder(3)]]
var g: Shelf = Shelf()
var sh: shared Shelf = shared Shelf()
var ss: [Cell, layout: soa] = [Cell(1), Cell(2)]
var ns: [Int] = [7, 8]
var shapes: [Shape] = [Circle(name(1)), Circle(name(2))]
var zs: [Holder] = [Holder(5), Holder(6)]

func pad(n0: Int) -> Int {
    var n = n0
    for i in range(3) { n += i }
    if n > 100 { println("big") }
    return n
}
func one() -> Int { return 1 }
func add1(k: Int) -> Int { return k + 1 }
func chg_other() -> Int {
    for i in range(40) { zs.push(Holder(i)) }
    return 1
}
func chg_handle() -> Int {
    sh = shared Shelf()
    return 1
}
'''

# place: (the place lent, its type, how a pointer `p` to it is read as a
# String, the list that is changed, a new element of it)
PLACES = {
    'global': ('xs[0]', 'Holder', '%s.note.upper()', 'xs', 'Holder(%s)'),
    'field': ('g.items[0]', 'Holder', '%s.note.upper()', 'g.items', 'Holder(%s)'),
    'inner': ('xss[0][1]', 'Holder', '%s.note.upper()', 'xss[0]', 'Holder(%s)'),
    'shared': ('sh.items[0]', 'Holder', '%s.note.upper()', 'sh.items', 'Holder(%s)'),
    'soa': ('ss[0]', 'Cell', '%s.note.upper()', 'ss', 'Cell(%s)'),
    'numbers': ('ns[0]', 'Int', '"{%s}"', 'ns', '%s'),
    'iface': ('shapes[0]', 'Shape', '%s.label().upper()', 'shapes', 'Circle(name(%s))'),
    'part': ('xs[0].note', 'String', '%s.upper()', 'xs', 'Holder(%s)'),
    'deep_part': ('xs[0].inner.note', 'String', '%s.upper()', 'xs', 'Holder(%s)'),
    'fixed': ('xs[0].fixed[1]', 'Int', '"{%s}"', 'xs', 'Holder(%s)'),
    'local': ('ls[0]', 'Holder', '%s.note.upper()', None, 'Holder(%s)'),
}
CALLEES = ('func', 'method', 'generic', 'iface', 'static', 'lambda', 'value', 'init')
CHANGES = ('grow', 'clear', 'pop', 'assign', 'nested_grow', 'value_grow')
NEAR = ('quiet', 'other', 'first', 'handle')
KINDS = {'ptr': '*', 'opt': '?*'}


def changers(place):
    """The functions that change the list of the place, each returning 1."""
    _, _, _, lst, new = PLACES[place]
    if lst is None:
        var, lst = 'var l: [Holder]', 'l'
    else:
        var = ''
    return ('func chg_grow(%s) -> Int {\n    for i in range(40) { %s.push(%s) }\n    return 1\n}\n'
            'func chg_clear(%s) -> Int {\n    %s.clear()\n    return 1\n}\n'
            'func chg_pop(%s) -> Int {\n    %s.pop()\n    return 1\n}\n'
            'func chg_assign(%s) -> Int {\n    %s = [%s]\n    return 1\n}\n'
            % (var, lst, new % 'i', var, lst, var, lst, var, lst, new % '9'))


def program(place, callee, operand, kind):
    elem, ty, reader, lst, _ = PLACES[place]
    local = lst is None
    if local and operand == 'value_grow':
        return None         # a function value cannot be given the local list
    if operand == 'handle' and place != 'shared':
        return None
    pt = KINDS[kind] + ty
    read = reader % 'p'
    params = 'a: Int, p: %s, k: Int' % pt
    if kind == 'opt':
        body = ('        pad(a + k)\n        if p != null { return %s }\n        return "null"\n' % read)
        init = ('        pad(a + k)\n        self.s = "null"\n        if p != null { self.s = %s }\n' % read)
    else:
        body = '        pad(a + k)\n        return %s\n' % read
        init = '        pad(a + k)\n        self.s = %s\n' % read
    arg = 'ls' if local else ''
    early, late = 'one()', 'one()'
    if operand in ('grow', 'clear', 'pop', 'assign'):
        late = 'chg_%s(%s)' % (operand, arg)
    elif operand == 'nested_grow':
        late = 'add1(chg_grow(%s))' % arg
    elif operand == 'value_grow':
        late = 'gf()'
    elif operand == 'other':
        late = 'chg_other()'
    elif operand == 'first':
        early = 'chg_grow(%s)' % arg
    elif operand == 'handle':
        late = 'chg_handle()'
    src = HEAD + changers(place)
    target = 'take'
    if callee in ('func', 'value'):
        src += 'func take(%s) -> String {\n%s}\n' % (params, body)
    elif callee == 'method':
        src += ('object Tool {\n    val k: Int\n    func take(%s) -> String {\n%s    }\n}\n'
                'var tool: Tool = Tool(1)\n' % (params, body))
        target = 'tool.take'
    elif callee == 'generic':
        src += ('object GTool[K] {\n    val k: K\n    func take(%s) -> String {\n%s    }\n}\n'
                'var gtool: GTool[Int] = GTool[Int](1)\n' % (params, body))
        target = 'gtool.take'
    elif callee == 'iface':
        src += ('interface Job { func take(%s) -> String }\n'
                'object Worker impl Job {\n    val k: Int\n    func take(%s) -> String {\n%s    }\n}\n'
                'var job: Job = Worker(1)\n' % (params, params, body))
        target = 'job.take'
    elif callee == 'static':
        src += ('object Tool {\n    val k: Int\n    static func take(%s) -> String {\n%s    }\n}\n'
                % (params, body))
        target = 'Tool.take'
    elif callee == 'init':
        src += ('object Rd {\n    var s: String\n    init(%s) {\n%s    }\n}\n' % (params, init))
    lines = ''
    if local:
        lines += '    var ls: [Holder] = [Holder(1), Holder(2)]\n    ls.push(Holder(3))\n'
    if operand == 'value_grow':
        lines += '    val gf = chg_grow\n'
    if callee == 'lambda':
        lines += '    val f = func(%s) -> String {\n%s    }\n' % (params, body)
        target = 'f'
    elif callee == 'value':
        lines += '    val f = take\n'
        target = 'f'
    args = '%s, %s, %s' % (early, elem, late)
    if callee == 'init':
        lines += '    val r = Rd(%s)\n    println(r.s)\n' % args
    else:
        lines += '    println(%s(%s))\n' % (target, args)
    lines += '    println("end")\n'
    return src + 'func main() {\n%s}\n' % lines


def matrix():
    out = []
    for place in PLACES:
        for callee in CALLEES:
            for operand in CHANGES + NEAR:
                if program(place, callee, operand, 'ptr') is not None:
                    out.append(('%s-%s-%s' % (place, callee, operand), place, callee, operand))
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
    rc, o, e = run([ironc, 'check', '--borrow-check=off', stem + '.iron'], d)
    if rc != 0:
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        return 'rejected: %s' % (','.join(found) or 'rc=%d' % rc), ''
    rc, o, e = run([ironc, 'build', '--borrow-check=off'] + BUILD_FLAGS + [stem + '.iron', '-o', stem], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:], ''
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './' + stem], d)
    if 'Invalid read' in e or 'Invalid write' in e:
        return 'invalid', o
    if PIN in e:
        return 'pin', o
    if rc == 0:
        return 'clean', o
    return 'rc=%d: %s' % (rc, e.strip()[:200]), o


def one(args):
    ironc, work, name, place, callee, operand, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    ends = {k: outcome(ironc, d, k, program(place, callee, operand, k), valgrind) for k in KINDS}
    want = 'pin' if operand in CHANGES else 'clean'
    problems, opens = [], []
    for k, (end, _) in ends.items():
        if end == want:
            continue
        if want == 'pin' and (end in ('invalid', 'clean') or end.startswith('rc=')):
            opens.append('%s ends %s, expected pin' % (KINDS[k], end))
        else:
            problems.append('%s ends %s, expected %s' % (KINDS[k], end, want))
    if want == 'clean' and ends['ptr'][1] != ends['opt'][1]:
        problems.append('the output differs between *T and ?*T')
    return name, problems, opens, '%s | %s' % (ends['ptr'][0], ends['opt'][0])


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
        print('pointer_operand_held_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind,) for c in cells]))
    bad = n_open = 0
    for name, problems, opens, verdict in results:
        if verdicts:
            print('%-32s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d programs in pairs, %d not held, %d failed' % (len(results), n_open, bad))
    if bad:
        return 1
    print('pointer_operand_held_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
