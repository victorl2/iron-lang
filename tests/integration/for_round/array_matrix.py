#!/usr/bin/env python3
"""The copy a loop over an array of fixed size or a bounded vector owns (#2136).

`for x in a` over an array of fixed size or a bounded vector reads every
element out of a copy of the array the loop took when it started. Code a
round runs may replace an element where the array is kept, or the whole
array, or shorten a bounded vector; the variable of that round and of
every later round still reads the copy. The generated code makes the copy
own what it copied, for the element kinds whose copy runs no code of the
program and clones no buffer (hir_to_lir.c, loop_copy_kind; the kinds the
loop keeps by a pin are in array_pins_matrix.py).

This writes one program for every combination that makes sense of

  kind       what the element is (KINDS below)
  container  `[T; 3]` or `[T; <= 4]` holding three elements
  place      where the array is: a global, a field of `self`, a field of
             an object behind a `shared` handle, a field of an element of
             a list (`self.rows[0].xs`), a `var` parameter, a parameter
             taken by value, a `var` local given to a callee by `var`
  route      who makes the change: a function value read out of a field,
             a method reached through an interface, a function called by
             name
  change     the element of this round or of the next is replaced, a part
             of it is replaced, the whole array is replaced; a bounded
             vector loses its last element, is emptied, or gains one; the
             list the array lies in grows
  exit       how the round ends after the change

builds each without the checker and runs it under valgrind. Every program
is accepted by `check` without the checker, makes no memory error, loses
no memory, and prints, for every round that prints, what the element held
when the loop started: the loop reads its copy. An element with a `drop`
block (the kind `dropped`) has one owner, the array: releasing it where
the array lies while the loop has still to finish reading it (the element
or the whole array replaced, a bounded vector emptied or popped) stops the
program before the block runs, by the guard of the loop (#2398). An array
taken by value is not copied for the call either (a call runs no `drop`
block, #2907): the caller keeps what it owns and guards the place it was
read from, and the same release under the call stops the program by the
guard of the call.

  array_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                  [--stride N] [--expect-unkept]

--expect-unkept is for a compiler from before the change: memory errors
and wrong values are counted and are not failures.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

N = 3


def name_len(i):
    return len(f'name number {i} long enough for the heap')


TREE = '''enum Tree { Leaf(String), Fork(Tree, Tree) }
func tl(t: Tree) -> Int {
    match t {
        Tree.Leaf(s) -> { return s.upper().len() }
        Tree.Fork(l, r) -> { return tl(l) + tl(r) }
    }
}
func pair(i: Int) -> Tree { return Tree.Fork(Tree.Leaf(name(i)), Tree.Leaf(name(i * 100))) }
'''

# kind -> (declarations, element type, constructor of element `{i}`,
#          read of the variable `x` as an Int (through the bytes of every
#          String it reaches), model of that read for id i,
#          changes of a part: name -> statement on the element `{at}`)
KINDS = {
    'str': ('', 'String', 'name({i})', 'x.upper().len()', name_len, {}),
    'opt': ('', 'String?', 'name({i})', 'optlen(x)', name_len,
            {'null': '{at} = null'}),
    'row': ('''object Row {
    var label: String
    var note: String?
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.note = name(i + 1)
        self.n = i
    }
}
''', 'Row', 'Row({i})', 'x.label.upper().len() * 1000 + optlen(x.note) + x.n',
            lambda i: name_len(i) * 1000 + name_len(i + 1) + i,
            {'label': '{at}.label = name({v})', 'note': '{at}.note = null'}),
    'tree': (TREE, 'Tree', 'pair({i})', 'tl(x)', lambda i: name_len(i) + name_len(i * 100),
             {'leaf': '{at} = Tree.Leaf(name({v}))'}),
    'handle': ('''object Bx {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
}
''', 'shared Bx', 'shared Bx({i})', 'x.s.upper().len() * 1000 + x.n',
               lambda i: name_len(i) * 1000 + i, {}),
    'wrap': (TREE + '''object Wrap {
    var t: Tree
    var label: String
    init(i: Int) {
        self.t = pair(i)
        self.label = name(i + 1)
    }
}
''', 'Wrap', 'Wrap({i})', 'tl(x.t) * 1000 + x.label.upper().len()',
             lambda i: (name_len(i) + name_len(i * 100)) * 1000 + name_len(i + 1),
             {'tree': '{at}.t = Tree.Leaf(name({v}))', 'label': '{at}.label = name({v})'}),
    'nest': ('', '[String; 2]', '[name({i}), name({i} + 50)]',
             'x[0].upper().len() * 1000 + x[1].upper().len()',
             lambda i: name_len(i) * 1000 + name_len(i + 50),
             {'cell': '{at}[0] = name({v})'}),
    'tagged': ('''enum Kind { Plain, Named(String) }
func klen(k: Kind) -> Int {
    match k {
        Kind.Named(s) -> { return s.upper().len() }
        Kind.Plain -> { return 0 }
    }
}
object Tagged {
    var label: String
    var kind: Kind
    init(i: Int) {
        self.label = name(i)
        self.kind = Kind.Named(name(i * 100))
    }
}
''', 'Tagged', 'Tagged({i})', 'x.label.upper().len() * 1000 + klen(x.kind)',
               lambda i: name_len(i) * 1000 + name_len(i * 100),
               {'kind': '{at}.kind = Kind.Plain'}),
    # Kept by a count of every counted part, and no copy is made: the copy
    # or the drop of the element would run a block of the program or
    # release a handle. The element itself is guarded where the array
    # lies (DROP_KINDS).
    'dropped': ('''var drops: Int = 0
object Dropped {
    var label: String
    var note: String?
    init(i: Int) {
        self.label = name(i)
        self.note = name(i + 1)
    }
    drop { drops = drops + 1 }
}
''', 'Dropped', 'Dropped({i})', 'x.label.upper().len() * 1000 + optlen(x.note)',
                lambda i: name_len(i) * 1000 + name_len(i + 1),
                {'label': '{at}.label = name({v})'}),
    'held': ('''object Bx {
    var s: String
    init(i: Int) { self.s = name(i) }
}
object Held {
    var b: shared Bx
    var label: String
    init(i: Int) {
        self.b = shared Bx(i)
        self.label = name(i + 1)
    }
}
''', 'Held', 'Held({i})', 'x.b.s.upper().len() * 1000 + x.label.upper().len()',
             lambda i: name_len(i) * 1000 + name_len(i + 1),
             {'b': '{at}.b = shared Bx({v})', 'label': '{at}.label = name({v})'}),
}

# The kinds whose element is an object with a `drop` block, and what the
# guard of the loop says when one is released under the loop (#2398).
DROP_KINDS = ('dropped',)
GUARDED = ('an element that a for loop is reading was released',
           'pop() of an element that is in use',
           # the guard of the call that was given the array by value (#2907)
           'a part of a value that is in use was released')

CONTAINERS = ('fixed', 'bounded')
PLACES = ('global', 'self', 'handle', 'inlist', 'param', 'byvalue', 'local')
ROUTES = ('fnvalue', 'iface', 'callee')
TARGETS = ('own', 'next')
EXITS = ('end', 'continue', 'break', 'return')


def program(kind, container, place, route, change, target, exit_):
    decls, ty, mk, read, _, parts = KINDS[kind]
    aty = f'[{ty}; {N}]' if container == 'fixed' else f'[{ty}; <= {N + 1}]'
    lit = '[' + ', '.join(mk.format(i=i + 1) for i in range(N)) + ']'
    lst = {'global': 'garr', 'self': 'store.xs', 'handle': 'store.inner.xs',
           'inlist': 'store.rows[0].xs', 'param': 'given', 'byvalue': 'given',
           'local': 'xs'}[place]
    at = f'{lst}[t]'
    v = '(10 + i)'
    if change == 'elem':
        stmt = f'{at} = {mk.format(i=v)}'
    elif change == 'all':
        stmt = f'{lst} = [' + ', '.join(mk.format(i=f'({v} + {k * 20})') for k in range(N)) + ']'
    elif change == 'pop':
        stmt = f'if {lst}.len() > 0 {{ {lst}.pop() }}'
    elif change == 'clear':
        stmt = f'{lst}.clear()'
    elif change == 'push':
        stmt = f'if {lst}.len() < {N + 1} {{ {lst}.push({mk.format(i=v)}) }}'
    elif change == 'grow':
        stmt = 'for k in range(40) { store.rows.push(Holder()) }'
    else:
        stmt = parts[change].format(at=at, v=v)
    out = ['func name(i: Int) -> String { return "name number {i} long enough for the heap" }',
           'func optlen(s: String?) -> Int {',
           '    if s != null { return s.upper().len() }',
           '    return 0',
           '}',
           decls.rstrip('\n')]
    out.append(f'''interface Agent {{
    func act(i: Int) -> Void
}}
object Changer impl Agent {{
    var calls: Int
    init() {{ self.calls = 0 }}
    func act(i: Int) -> Void {{
        self.calls = self.calls + 1
        change(i)
    }}
}}
object Holder {{
    var xs: {aty}
    init() {{ self.xs = {lit} }}
}}
object Store {{
    var xs: {aty}
    var inner: shared Holder
    var rows: [Holder]
    var hook: func(Int) -> Void
    var agent: Agent
    init() {{
        self.xs = {lit}
        self.inner = shared Holder()
        self.rows = [Holder()]
        self.hook = func(i: Int) {{}}
        self.agent = Changer()
    }}''')
    call = {'fnvalue': 'self.hook(i)', 'iface': 'self.agent.act(i)', 'callee': 'change(i)'}[route]
    over = {'global': 'garr', 'self': 'self.xs', 'handle': 'self.inner.xs',
            'inlist': 'self.rows[0].xs', 'param': 'xs', 'byvalue': 'xs', 'local': 'mine'}[place]
    local = ''
    if place == 'local':
        call = 'change_in(mine, i)'
        local = f'        var mine: {aty} = {lit}\n'
    params = {'param': f'var xs: {aty}', 'byvalue': f'xs: {aty}'}.get(place, '')
    tail = {'end': '',
            'continue': '            if i == 1 { continue }\n',
            'break': '            if i == 2 { break }\n',
            'return': '            if i == 2 { return 0 }\n'}[exit_]
    out.append(f'''    func run({params}) -> Int {{
        var i = 0
{local}        for x in {over} {{
            {call}
            i = i + 1
{tail}            println("{{{read}}}")
        }}
        return 1
    }}
}}
var store = Store()
var garr: {aty} = {lit}
var given: {aty} = {lit}
{'func change(i: Int) {}' if place == 'local' else ''}
func {'change_in(var xs: ' + aty + ', i: Int)' if place == 'local' else 'change(i: Int)'} {{
    val t = {'i' if target == 'own' else f'(i + 1) % {N}'}
    {stmt}
}}
func main() {{
    {'' if place == 'local' else 'store.hook = change'}
    println("{{store.run({'given' if place in ('param', 'byvalue') else ''})}}")
}}''')
    return '\n'.join(x for x in out if x) + '\n'


def expected(kind, exit_, change='', place=''):
    """(lines printed, stopped): every round reads the copy the loop took."""
    model = KINDS[kind][4]
    lines = []
    done = None
    # The first round releases an element no round has ended for (its own
    # or the next one, or all of them), before it prints anything.
    if kind in DROP_KINDS and change in ('elem', 'all', 'pop', 'clear'):
        return lines, True
    for r in range(N):
        i = r + 1
        if exit_ == 'continue' and i == 1:
            continue
        if exit_ == 'break' and i == 2:
            break
        if exit_ == 'return' and i == 2:
            done = 0
            break
        lines.append(str(model(r + 1)))
    lines.append(str(1 if done is None else done))
    return lines, False


def cases():
    for kind in KINDS:
        for container in CONTAINERS:
            changes = ['elem', 'all'] + list(KINDS[kind][5])
            if container == 'bounded':
                changes += ['pop', 'clear', 'push']
            for place in PLACES:
                for change in changes + (['grow'] if place == 'inlist' else []):
                    for route in ROUTES:
                        if place == 'local' and route != 'callee':
                            continue
                        for target in TARGETS:
                            # the target matters only where one element is named
                            if target == 'next' and change in ('all', 'pop', 'clear', 'push', 'grow'):
                                continue
                            for exit_ in EXITS:
                                # every way out for the plain replacement; the
                                # others run to the end or break
                                if change != 'elem' and exit_ in ('continue', 'return'):
                                    continue
                                yield kind, container, place, route, change, target, exit_


def run_one(ironc, work, case, expect_unkept):
    kind, container, place, route, change, target, exit_ = case
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(program(*case))
    p = subprocess.run([ironc, 'check', '--borrow-check=off', src], capture_output=True, text=True, timeout=300)
    if p.returncode != 0:
        return tag, 'fail', f'rejected (default):\n{p.stdout[-600:]}{p.stderr[-600:]}'
    exe = os.path.join(work, tag + '.bin')
    p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600,
                       cwd=work)
    if p.returncode != 0:
        return tag, 'fail', f'does not build:\n{p.stdout[-600:]}{p.stderr[-600:]}'
    want, stops = expected(kind, exit_, change, place)
    leaks = 'none' if stops else 'definite,indirect'
    p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                        f'--errors-for-leak-kinds={leaks}', exe],
                       capture_output=True, text=True, timeout=600, cwd=work)
    os.remove(exe)
    bad = None
    if ('Invalid ' in p.stderr or p.returncode == 77 or
            ('definitely lost' in p.stderr and not stops)):
        bad = 'memory error:\n' + p.stderr[:900]
    elif stops:
        if not (p.returncode in (134, -6) and any(m in p.stderr for m in GUARDED)):
            bad = f'expected the guard of the loop to stop it (exit {p.returncode}):\n{p.stdout[-300:]}{p.stderr[:600]}'
        elif p.stdout.split('\n')[:-1] != want:
            bad = f'printed {p.stdout.splitlines()} before the guard stopped it, expected {want}'
    elif p.returncode != 0:
        bad = f'exit {p.returncode}:\n{p.stderr[:900]}'
    elif p.stdout.split('\n')[:-1] != want:
        bad = f'printed {p.stdout.splitlines()} expected {want}'
    if bad is None:
        return tag, 'stop' if stops else 'ok', ''
    return (tag, 'unkept', bad) if expect_unkept else (tag, 'fail', bad)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, expect_unkept, listing = 4, 1, None, False, False
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--expect-unkept':
            expect_unkept = True; i += 1
        elif args[i] == '--list':
            listing = True; i += 1
        else:
            print(f'unknown argument {args[i]}')
            return 2
    todo = [c for n, c in enumerate(cases()) if n % stride == 0 and (not only or only in '_'.join(c))]
    if listing:
        for c in todo:
            print('_'.join(c))
        return 0
    try:
        subprocess.run(['valgrind', '--version'], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        print('for_array_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'unkept': 0, 'fail': 0}
    by_kind = {}
    failed = []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, expect_unkept), todo):
            counts[status] += 1
            if status not in ('ok', 'stop'):
                k = tag.split('_')[0]
                by_kind[k] = by_kind.get(k, 0) + 1
                if len(failed) < 12:
                    failed.append((tag, status, detail))
    for tag, status, detail in failed:
        if status == 'fail' or expect_unkept:
            print(f'{status.upper()} {tag}: {detail}')
    summary = (f'{len(todo)} programs: {counts["ok"]} read what the loop copied, '
               f'{counts["stop"]} stopped by the guard of the loop')
    if expect_unkept:
        print(f'for_array_matrix with a compiler from before the copy: {summary}, '
              f'{counts["unkept"]} with a memory error or another value {sorted(by_kind.items())}')
        return 0
    if counts['fail']:
        print(f'FAIL: for_array_matrix: {counts["fail"]} of {summary} {sorted(by_kind.items())}')
        return 1
    print(f'for_array_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
