#!/usr/bin/env python3
"""The variable of a `for` loop is kept for the round (#2287, #2136).

The variable of `for x in xs` is the bytes of the element. Code a round
runs may replace the element where it sits; the list does not change, so
the pin of the loop does not stop it. The generated code keeps the element
for each round in which such code may run.

This writes one program for every combination that makes sense of

  kind    what the element is (KINDS below)
  place   where the list is: a field of `self`, a field of an object behind
          a `shared` handle kept in a field, a `var` parameter, a parameter
          taken by value (`byvalue`: the caller's buffer), a local of
          the function that loops (`local`: nothing the round calls can
          name such a list, and its keep is taken out unless the round
          hands the list over itself, which is what these programs do: the
          change is made through a `var` parameter, or, for `localview`,
          through a writable view taken before the loop and given to a
          callee, which replaces the element)
  route   who makes the change: a function value read out of a field, a
          method reached through an interface, a function called by name
  change  what is done (per kind): the element of this round is replaced,
          the element of the next round is replaced, a part of the element
          is replaced, or something behind a buffer the element owns is
          changed where it is
  exit    how the round ends after the change: it runs to its end, with
          `continue`, with `break`, with `return`

builds each in the default mode and runs it under valgrind. A program

  - is accepted by `check` in the default mode (the function-value
    route also with --borrow-check=strict: the checker does not follow
    it, which is why the keep is not left to it; the interface route is
    E0377 with the checker since #2135);
  - never makes a memory error and loses no memory;
  - ends normally and prints what the model below says the variable read
    (the value the element had when the round started; for a change behind
    a buffer the variable shares with the element, the value as it is now,
    as before the keep), or
  - is stopped by the pin ("list changed while a pointer to one of its
    elements is in use") where the change frees or moves a buffer the
    variable may read: the element of the round under way is, or owns, a
    list, a map or a set and is replaced, or its map is grown., or
  - is stopped by the guard of the round ("an element that a for loop is
    reading was released", #2382) where the change would run the `drop`
    block of an object the variable is reading: the element of the round
    under way is, or holds in its own bytes, an object with a `drop`
    block, and it or that part is replaced. No `drop` block has run when
    the program stops.

For the kinds that are, or hold in their own bytes, an object with a
`drop` block, the same programs are written over an array of fixed size
and over a bounded vector as well (#2398; `fixed` and `bounded` at the end
of the name). Such a loop reads every element out of a copy of the array
it took when it started and guards the elements it has not finished
reading, so the element of a later round counts like that of the round
under way: both targets are stopped by the guard, before a `drop` block
runs. A third target, `done`, replaces the element of the round before,
which no round reads again: the program runs to its end and prints what
the elements were when the loop started.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-unkept]

--stride N takes every Nth program. --expect-unkept is for a compiler from
before the change: memory errors and wrong values are counted and are not
failures (the evidence of what the keep closed).
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'
GUARD = 'an element that a for loop is reading was released'


def name_len(i):
    return len(f'name number {i} long enough for the heap')


# kind -> (declarations, element type, constructor of element `i`,
#          read of the variable `x` as an Int, model of that read for id i,
#          changes: name -> (statement on `{at}` with the new id `{v}`,
#                            what it does in the model))
# A change is modelled as: 'new' the element becomes id v; 'part' the read
# of that element becomes that of id v; 'behind' the same, and the variable
# of the round under way sees it (it reads through a buffer it shares with
# the element); 'stop' the pin stops the program; 'guard' the guard of the
# round stops it when the element is that of the round under way, and the
# element becomes id v (and one `drop` block runs) when it is another;
# 'tok' the same for a part: the read of another element becomes that of
# its new token and its old number.
KINDS = {
    'str': ('', 'String', 'name({i})', 'x.len()', name_len,
            {'elem': ('{at} = name({v})', 'new')}),
    'opt': ('', 'String?', 'name({i})', 'optlen(x)', name_len,
            {'elem': ('{at} = name({v})', 'new'),
             'null': ('{at} = null', 'null')}),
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
''', 'Row', 'Row({i})', 'x.label.len() * 1000 + x.n', lambda i: name_len(i) * 1000 + i,
            {'elem': ('{at} = Row({v})', 'new')}),
    'tree': ('''enum Tree { Leaf(String), Fork(Tree, Tree) }
func tl(t: Tree) -> Int {
    match t {
        Tree.Leaf(s) -> { return s.len() }
        Tree.Fork(l, r) -> { return tl(l) + tl(r) }
    }
}
func pair(i: Int) -> Tree { return Tree.Fork(Tree.Leaf(name(i)), Tree.Leaf(name(i * 100))) }
''', 'Tree', 'pair({i})', 'tl(x)', lambda i: name_len(i) + name_len(i * 100),
             {'elem': ('{at} = pair({v})', 'new'),
              'leaf': ('{at} = Tree.Leaf(name({v}))', 'leaf')}),
    'handle': ('''object Bx {
    var s: String
    var n: Int
    init(i: Int) {
        self.s = name(i)
        self.n = i
    }
}
''', 'shared Bx', 'shared Bx({i})', 'x.s.len() * 1000 + x.n', lambda i: name_len(i) * 1000 + i,
               {'elem': ('{at} = shared Bx({v})', 'new')}),
    'tagged': ('''enum Kind { Plain, Named(String) }
func klen(k: Kind) -> Int {
    match k {
        Kind.Named(s) -> { return s.len() }
        Kind.Plain -> { return 0 }
    }
}
object Tagged {
    var label: String
    var kind: Kind
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.kind = Kind.Named(name(i * 100))
        self.n = i
    }
    drop { drops = drops + 1 }
}
''', 'Tagged', 'Tagged({i})', 'x.label.len() * 1000 + klen(x.kind) + x.n',
               lambda i: name_len(i) * 1000 + name_len(i * 100) + i,
               {'elem': ('{at} = Tagged({v})', 'guard')}),
    'order': ('''object Order {
    var sym: String
    var fills: [Int]
    init(i: Int) {
        self.sym = name(i)
        self.fills = [i, i + 1]
    }
}
''', 'Order', 'Order({i})', 'x.sym.len() * 1000 + x.fills[0]', lambda i: name_len(i) * 1000 + i,
              {'elem': ('{at} = Order({v})', 'stop'),
               'cell': ('{at}.fills[0] = {v}', 'behind'),
               'sym': ('{at}.sym = name({v})', 'sym')}),
    'book': ('''object Book {
    var sym: String
    var levels: Map[Int, Int]
    init(i: Int) {
        self.sym = name(i)
        self.levels = Map[Int, Int]()
        self.levels.put(1, i)
    }
}
func grow(var m: Map[Int, Int]) {
    for k in range(40) { m.put(k + 2, k) }
}
''', 'Book', 'Book({i})', 'x.sym.len() * 1000 + x.levels.get(1)', lambda i: name_len(i) * 1000 + i,
             {'elem': ('{at} = Book({v})', 'stop'),
              'put': ('{at}.levels.put(1, {v})', 'behind'),
              'grow': ('grow({at}.levels)', 'stop')}),
    'mapel': ('''func mk(i: Int) -> Map[String, Int] {
    var m = Map[String, Int]()
    m.put("k", i)
    return m
}
''', 'Map[String, Int]', 'mk({i})', 'x.get("k")', lambda i: i,
              {'elem': ('{at} = mk({v})', 'stop'),
               'put': ('{at}.put("k", {v})', 'behind')}),
    'listel': ('', '[String]', '[name({i}), name({i})]', 'x[0].len()', name_len,
               {'elem': ('{at} = [name({v}), name({v})]', 'stop'),
                'cell': ('{at}[0] = name({v})', 'behind')}),
    # #2382, added after the others so that the programs --stride picked
    # before are the same. A `nocopy` object with a `drop` block; an
    # object that holds one with a `drop` block in a field, replaced as a
    # whole and by the field; the same in an optional field, set to null.
    'res': ('''nocopy object Res {
    var label: String
    var n: Int
    init(i: Int) {
        self.label = name(i)
        self.n = i
    }
    drop { drops = drops + 1 }
}
''', 'Res', 'Res({i})', 'x.label.upper().len() * 1000 + x.n', lambda i: name_len(i) * 1000 + i,
            {'elem': ('{at} = Res({v})', 'guard')}),
    'holds': ('''object Tok {
    var label: String
    init(i: Int) { self.label = name(i) }
    drop { drops = drops + 1 }
}
object Holds {
    var tok: Tok
    var n: Int
    init(i: Int) {
        self.tok = Tok(i)
        self.n = i
    }
}
''', 'Holds', 'Holds({i})', 'x.tok.label.len() * 1000 + x.n', lambda i: name_len(i) * 1000 + i,
              {'elem': ('{at} = Holds({v})', 'guard'),
               'tok': ('{at}.tok = Tok({v})', 'tok')}),
    'optres': ('''object Tok {
    var label: String
    init(i: Int) { self.label = name(i) }
    drop { drops = drops + 1 }
}
object Slot {
    var tok: Tok?
    var n: Int
    init(i: Int) {
        self.tok = Tok(i)
        self.n = i
    }
}
func toklen(t: Tok?) -> Int {
    if t != null { return t.label.len() }
    return 0
}
''', 'Slot', 'Slot({i})', 'toklen(x.tok) * 1000 + x.n', lambda i: name_len(i) * 1000 + i,
               {'elem': ('{at} = Slot({v})', 'guard'),
                'null': ('{at}.tok = null', 'tok')}),
}
# The kinds whose `drop` blocks count in `drops`.
COUNTED = ('tagged', 'res', 'holds', 'optres')

PLACES = ('self', 'handle', 'param', 'byvalue', 'local', 'localview')
ROUTES = ('fnvalue', 'iface', 'callee')
TARGETS = ('own', 'next')
EXITS = ('end', 'continue', 'break', 'return')
N = 3


# The containers of #2398, their places and their third target.
CONTAINERS = ('fixed', 'bounded')
ARRAY_PLACES = ('self', 'handle', 'param', 'local')


def program(kind, place, route, change, target, exit_, container='list'):
    decls, ty, mk, read, _, changes = KINDS[kind]
    stmt, _ = changes[change]
    if target == 'done':
        stmt = 'if t >= 0 {{ ' + stmt + ' }}'
    arr = {'list': f'[{ty}]', 'fixed': f'[{ty}; {N}]', 'bounded': f'[{ty}; <= {N + 1}]'}[container]
    lst = {'self': 'store.xs', 'handle': 'store.inner.xs', 'param': 'given', 'byvalue': 'given', 'local': 'xs', 'localview': 'm'}[place]
    at = f'{lst}[t]'
    out = ['func name(i: Int) -> String { return "name number {i} long enough for the heap" }',
           'func optlen(s: String?) -> Int {',
           '    if s != null { return s.len() }',
           '    return 0',
           '}',
           'var drops: Int = 0',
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
object Inner {{
    var xs: {arr}
    init() {{ self.xs = [{", ".join(mk.format(i=i + 1) for i in range(N))}] }}
}}
object Store {{
    var xs: {arr}
    var inner: shared Inner
    var hook: func(Int) -> Void
    var agent: Agent
    init() {{
        self.xs = [{", ".join(mk.format(i=i + 1) for i in range(N))}]
        self.inner = shared Inner()
        self.hook = func(i: Int) {{}}
        self.agent = Changer()
    }}''')
    call = {'fnvalue': 'self.hook(i)', 'iface': 'self.agent.act(i)', 'callee': 'change(i)'}[route]
    over = {'self': 'self.xs', 'handle': 'self.inner.xs', 'param': 'xs', 'byvalue': 'xs', 'local': 'mine', 'localview': 'mine'}[place]
    local = ''
    if place in ('local', 'localview'):
        call = 'change_in(mine, i)' if place == 'local' else 'change_in(m, i)'
        local = f'        var mine: {arr} = [{", ".join(mk.format(i=i + 1) for i in range(N))}]\n'
        if place == 'localview':
            local += '        val m = mine.view_mut()\n'
    params = {'param': 'var xs: ' + arr, 'byvalue': 'xs: ' + arr}.get(place, '')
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
var given: {arr} = [{", ".join(mk.format(i=i + 1) for i in range(N))}]
{'func change(i: Int) {}' if place in ('local', 'localview') else ''}
func {'change_in(var xs: ' + arr + ', i: Int)' if place == 'local' else 'change_in(m: ViewMut[' + ty + '], i: Int)' if place == 'localview' else 'change(i: Int)'} {{
    val t = {'i' if target == 'own' else 'i - 1' if target == 'done' else f'(i + 1) % {N}'}
    {stmt.format(at=at, v='(10 + i)')}
}}
func main() {{
    {'' if place in ('local', 'localview') else 'store.hook = change'}
    println("{{store.run({'given' if place in ('param', 'byvalue') else ''})}}")
    println("drops {{drops}}")
}}''')
    return '\n'.join(x for x in out if x) + '\n'


def expected(kind, change, target, exit_, place='self', container='list'):
    """The lines the program prints, None when the pin stops it, GUARD
    when the guard of the round does."""
    _, _, _, _, model, changes = KINDS[kind]
    _, effect = changes[change]
    if effect in ('guard', 'tok'):
        # the guard is on what the variable of the round under way reads,
        # and, for a loop over an array of fixed size or a bounded vector,
        # on what the rounds to come will read (the first round replaces
        # the element of the second)
        if target == 'own' or (target == 'next' and container != 'list'):
            return GUARD
        effect = 'new' if effect == 'guard' else 'tok'
    if effect == 'stop':
        # the pin is on what the variable of the round under way reads
        if target == 'own':
            return None
        effect = 'none' if change == 'grow' else 'new'
    # each element: (id its read is modelled by, variant)
    state = [(i + 1, 'whole') for i in range(N)]

    def value(e):
        i, variant = e
        if variant == 'null':
            return 0
        if variant == 'leaf':
            return name_len(i)
        if variant == 'sym':     # Order.sym replaced: fills[0] is the old one
            return name_len(i[0]) * 1000 + i[1]
        if variant == 'tok':     # the token replaced (or null): the number is the old one
            return (0 if change == 'null' else name_len(i[0])) * 1000 + i[1]
        if variant == 'behind':  # the part behind the buffer is the new id
            if kind in ('order', 'book'):
                return name_len(i[0]) * 1000 + i[1]
            if kind == 'mapel':
                return i[1]
            return name_len(i[1])
        return model(i)

    lines = []
    drops = 0
    done = None
    for r in range(N):
        at_start = state[r]
        t = r if target == 'own' else r - 1 if target == 'done' else (r + 1) % N
        v = 10 + r
        old = state[t]
        base = old[0] if old[1] in ('whole', 'leaf', 'null') else old[0][1] if old[1] == 'tok' else old[0][0]
        if t < 0:
            pass    # `done` in the first round: no round is over yet
        elif effect in ('new', 'leaf', 'null'):
            state[t] = (v, {'new': 'whole'}.get(effect, effect))
            drops += 1
        elif effect == 'sym':
            state[t] = ((v, base), 'sym')
        elif effect == 'tok':
            # (a token that is already null has no block to run)
            if not (change == 'null' and old[1] == 'tok'):
                drops += 1
            state[t] = ((v, base), 'tok')
        elif effect == 'behind':
            state[t] = ((base, v), 'behind')
        # the variable reads the element as it was when the round started,
        # except behind a buffer it shares with the element
        seen = state[r] if effect == 'behind' else at_start
        i = r + 1
        if exit_ == 'continue' and i == 1:
            continue
        if exit_ == 'break' and i == 2:
            break
        if exit_ == 'return' and i == 2:
            done = 0
            break
        lines.append(str(value(seen)))
    lines.append(str(1 if done is None else done))
    # a list that is a local of the function is dropped when it returns
    # (an element whose token was set to null has no block left to run)
    if place in ('local', 'localview'):
        drops += N - (sum(1 for e in state if e[1] == 'tok') if change == 'null' else 0)
    lines.append(f'drops {drops if kind in COUNTED else 0}')
    return lines


def cases():
    for kind in KINDS:
        for change in KINDS[kind][5]:
            for place in PLACES:
                for route in ROUTES:
                    if place in ('local', 'localview') and route != 'callee':
                        continue
                    # (a part of an element assigned through a writable
                    # view is stored in a copy, #2296)
                    if place == 'localview' and change != 'elem':
                        continue
                    for target in TARGETS:
                        for exit_ in EXITS:
                            yield kind, place, route, change, target, exit_
    # #2398, after the others so that the programs --stride picked before
    # are the same.
    for container in CONTAINERS:
        for kind in COUNTED:
            for change in KINDS[kind][5]:
                for place in ARRAY_PLACES:
                    for route in ROUTES:
                        if place == 'local' and route != 'callee':
                            continue
                        for target in TARGETS + ('done',):
                            for exit_ in EXITS:
                                yield kind, place, route, change, target, exit_, container


def run_one(ironc, work, case, expect_unkept):
    kind, place, route, change, target, exit_ = case[:6]
    container = case[6] if len(case) > 6 else 'list'
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(program(*case))
    # (the checker follows a callee, and a function value run under a list
    # that was lent by value)
    modes = [[]] + ([['--borrow-check=strict']] if route == 'fnvalue' and place != 'byvalue' else [])
    for mode in modes:
        p = subprocess.run([ironc, 'check', src] + mode, capture_output=True, text=True, timeout=300)
        if p.returncode != 0:
            return tag, 'fail', f'rejected ({" ".join(mode) or "default"}):\n{p.stdout[-600:]}{p.stderr[-600:]}'
    exe = os.path.join(work, tag + '.bin')
    p = subprocess.run([ironc, 'build', src, '-o', exe], capture_output=True, text=True, timeout=600,
                       cwd=work)
    if p.returncode != 0:
        return tag, 'fail', f'does not build:\n{p.stdout[-600:]}{p.stderr[-600:]}'
    p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                        '--errors-for-leak-kinds=definite,indirect', exe],
                       capture_output=True, text=True, timeout=600)
    os.remove(exe)
    want = expected(kind, change, target, exit_, place, container)
    bad = None
    if 'Invalid ' in p.stderr or 'definitely lost' in p.stderr or p.returncode == 77:
        bad = 'memory error:\n' + p.stderr[:900]
    elif want is None:
        if not (p.returncode in (134, -6) and PIN in p.stderr):
            bad = f'expected the pin to stop it (exit {p.returncode}):\n{p.stdout[-300:]}{p.stderr[:600]}'
    elif want == GUARD:
        # stopped before the `drop` block ran: nothing was printed after it
        if not (p.returncode in (134, -6) and GUARD in p.stderr and 'drops' not in p.stdout):
            bad = f'expected the guard of the round to stop it (exit {p.returncode}):\n{p.stdout[-300:]}{p.stderr[:600]}'
    elif p.returncode != 0:
        bad = f'exit {p.returncode}:\n{p.stderr[:900]}'
    elif p.stdout.split('\n')[:-1] != want:
        bad = f'printed {p.stdout.splitlines()} expected {want}'
    if bad is None:
        return tag, 'stop' if want is None else 'guard' if want == GUARD else 'ok', ''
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
        print('for_round_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'guard': 0, 'unkept': 0, 'fail': 0}
    failed = []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, expect_unkept), todo):
            counts[status] += 1
            if status in ('fail', 'unkept') and len(failed) < 12:
                failed.append((tag, status, detail))
    for tag, status, detail in failed:
        if status == 'fail' or expect_unkept:
            print(f'{status.upper()} {tag}: {detail}')
    summary = (f'{len(todo)} programs: {counts["ok"]} read what the model says, '
               f'{counts["stop"]} stopped at the pin, '
               f'{counts["guard"]} stopped by the guard of the round')
    if expect_unkept:
        print(f'for_round_matrix with a compiler from before the keep: {summary}, '
              f'{counts["unkept"]} with a memory error or another value')
        return 0
    if counts['fail']:
        print(f'FAIL: for_round_matrix: {counts["fail"]} of {summary}')
        return 1
    print(f'for_round_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
