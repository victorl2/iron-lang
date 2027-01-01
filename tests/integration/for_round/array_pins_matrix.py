#!/usr/bin/env python3
"""The pins of the copy a loop over an array owns (#2136).

`for x in a` over an array of fixed size or a bounded vector reads every
element out of a copy of the array the loop took when it started
(array_matrix.py). Where an element owns a list, a map, a set or a `Box`,
is or holds an interface value, or holds a part that is never copied (a
`nocopy` object, a lock, a channel), the copy cannot own a copy of the
element: it keeps what every element owns, as the round of a loop over a
list keeps one element (matrix.py). Every counted part is retained and
every buffer and cell is pinned when the loop starts; the end of a round
lets go what its element owns, and every way out of the loop lets go what
the elements no round has ended for own.

This writes one program for every combination that makes sense of

  kind       what the element is (the kinds of matrix.py with a part that
             is kept by a pin or by a count without a copy)
  container  `[T; 3]` or `[T; <= 4]` holding three elements
  place      where the array is (as in array_matrix.py)
  route      who makes the change: a function value read out of a field,
             a method reached through an interface, a function called by
             name
  change     per kind, on one element: it is replaced, a part of it is
             replaced, something behind a buffer it owns is changed where
             it is; and on the array: it is replaced, a bounded vector
             loses its last element, is emptied or gains one, the list
             the array lies in grows
  target     the element of this round (`own`), of the next round
             (`next`), or of the round before (`prev`: the loop has
             finished with it)
  exit       how the round ends after the change

builds each without the checker and runs it under valgrind. A program is
accepted by `check` without the checker, never makes a memory error and
loses no memory, and

  - ends normally and prints, for every round that prints, what the
    element held when the loop started (and, behind a buffer, a cell or a
    lock the copy shares with the element, what is there now), or
  - is stopped by the pin ("list changed while a pointer to one of its
    elements is in use") where the change frees or moves a buffer or a
    cell of an element the loop has still to read or is reading, or
  - is stopped by the guard of the loop ("an element that a for loop is
    reading was released", or the panic of `pop()`) where the change
    releases an object with a `drop` block in such an element, before
    the block runs (#2398). A change of an element the loop has finished
    with never stops.

  array_pins_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                       [--stride N] [--kinds KIND,KIND] [--expect-unkept]

--expect-unkept is for a compiler from before the change: memory errors,
wrong values and missing stops are counted and are not failures.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from matrix import KINDS as LIST_KINDS, PARTS, PIN, SHAPES, TAKEN, name_len  # noqa: E402
from matrix import GUARD as LOOP_GUARD  # noqa: E402

# The element is itself an interface value, which a list keeps in another
# form (a column for each implementor): these kinds are the array's own.
# 'ishape' has one implementor alive, which lies in the value; 'iwide' has
# two, and the large one is kept behind a pointer; 'ioptshape' is an
# optional one.
LIST_KINDS = dict(LIST_KINDS)
LIST_KINDS['ishape'] = (SHAPES, 'Shape', 'Circle(name({i}))', 'x.size()', name_len,
                        {'elem': ('{at} = Circle(name({v}))', 'new'),
                         'inside': ('{at}.rename(name({v}))', 'part')})
LIST_KINDS['iwide'] = (SHAPES + 'var spare: Shape = Circle(name(0))\n', 'Shape', 'Wide(name({i}))',
                       'x.size()', name_len,
                       {'elem': ('{at} = Wide(name({v}))', 'new'),
                        'other': ('{at} = Circle(name({v}))', 'new'),
                        'inside': ('{at}.rename(name({v}))', 'part')})
LIST_KINDS['ioptshape'] = (SHAPES + '''func osz(s: Shape?) -> Int {
    if s != null { return s.size() }
    return 0
}
''', 'Shape?', 'Circle(name({i}))', 'osz(x)', name_len,
                           {'elem': ('{at} = Circle(name({v}))', 'new'),
                            'null': ('{at} = null', 'null')})

N = 3
BOUND = 'bounded vector access out of bounds'
CHANGED = 'an object that is in use was changed'
WRITTEN = 'a value that is in use was changed'
GUARD = ('a part of a value that is in use was released', 'of an element that is in use')
# The guard of the loop on an object with a `drop` block (#2398): the
# release of an element the loop has not finished reading, or pop().
DROPS = (LOOP_GUARD, 'pop() of an element that is in use')

# kind -> (what the release of a whole element does, {change: effect}).
#   keep    every part the copy reads is counted, and the copy has a count:
#           the variable reads what the element had when the loop started
#   behind  the change is behind a buffer, a cell or a lock the copy shares
#           with the element: the variable reads what is there now
#   stop    the change frees or moves a buffer or a cell the copy has
#           pinned, or changes a map it has pinned (#3007)
#   drops   the change releases an object with a `drop` block where the
#           array lies: the guard of the loop stops it before the block
#           runs (#2398)
EFFECTS = {
    'order': ('stop', {'elem': 'drop', 'cell': 'behind', 'sym': 'keep'}),
    'book': ('stop', {'elem': 'drop', 'put': 'stop', 'grow': 'stop'}),
    'mapel': ('stop', {'elem': 'drop', 'put': 'stop'}),
    'listel': ('stop', {'elem': 'drop', 'cell': 'behind'}),
    # (an enum with a list in its payload is copied, list and all, as the
    # round of a loop over a list copies it)
    'bag': ('keep', {'elem': 'drop', 'nothing': 'keep'}),
    'boxed': ('stop', {'elem': 'drop', 'note': 'keep'}),
    'token': ('keep', {'elem': 'drop', 'note': 'keep'}),
    'named': ('keep', {'elem': 'drop', 'label': 'keep'}),
    'res': ('drops', {'elem': 'drop'}),
    'slot': ('keep', {'elem': 'drop', 'empty': 'keep'}),
    'locked': ('keep', {'elem': 'drop', 'note': 'keep', 'set': 'behind'}),
    'rwlocked': ('keep', {'elem': 'drop', 'set': 'behind'}),
    'chan': ('keep', {'elem': 'drop'}),
    'optlock': ('keep', {'elem': 'drop', 'null': 'keep'}),
    'vault': ('keep', {'elem': 'drop', 'slot': 'keep'}),
    # An element that is or holds, in its own bytes, an interface value or
    # an enum whose copy makes another value (HELD below): the loop holds
    # the place of that part where the array keeps it, so a value that is
    # replaced there (the part, or the element around it) is parked and
    # the variable reads what the element had. A large implementor kept
    # behind a pointer is read out of a copy of its cell the loop took
    # when it started (#2359), so a change of the value where it is
    # ('inside') is not seen, as for one that lies in the element's bytes.
    # What lies behind a list is read as it is now, and a list or a box
    # beside the part is pinned as for the kinds above.
    'holder': ('keep', {'elem': 'drop', 'shape': 'keep', 'other': 'keep', 'inside': 'keep'}),
    'wide': ('keep', {'elem': 'drop', 'shape': 'keep', 'other': 'keep', 'inside': 'keep'}),
    'optshape': ('keep', {'elem': 'drop', 'shape': 'keep', 'null': 'keep', 'take': 'taken'}),
    'vecshape': ('keep', {'elem': 'drop', 'slot': 'keep'}),
    'shapes': ('stop', {'elem': 'drop'}),
    'item': ('keep', {'elem': 'drop', 'empty': 'keep'}),
    # (an object with a `drop` block around the enum it holds: the object
    # is at no place the loop holds, and the guard of the loop stops its
    # release, #2398)
    'node': ('drops', {'elem': 'drop', 'tree': 'keep'}),
    'ledger': ('stop', {'elem': 'drop', 'tree': 'keep', 'cell': 'behind'}),
    'ifbox': ('keep', {'elem': 'drop', 'shape': 'keep', 'boxed': 'keep'}),
    'boxshape': ('keep', {'elem': 'drop', 'shape': 'keep', 'boxed': 'keep'}),
    'lockslot': ('keep', {'elem': 'drop', 'free': 'keep'}),
    'gated': ('keep', {'elem': 'drop', 'gate': 'keep'}),
    'ishape': ('keep', {'elem': 'drop', 'inside': 'keep'}),
    'iwide': ('keep', {'elem': 'drop', 'other': 'drop', 'inside': 'keep'}),
    'ioptshape': ('keep', {'elem': 'drop', 'null': 'keep'}),
}
# The kinds whose loop holds places in the array: `pop()` hands the last
# element to a new owner, which the hold cannot follow, so it stops while
# the loop has still to read that element (`pop() of an element that is in
# use`), and so does `take()` of a part the loop holds.
HELD = ('holder', 'wide', 'optshape', 'vecshape', 'item', 'node', 'ledger', 'ifbox', 'boxshape',
        'lockslot', 'gated', 'ishape', 'iwide', 'ioptshape')

CONTAINERS = ('fixed', 'bounded')
PLACES = ('global', 'self', 'handle', 'inlist', 'param', 'byvalue', 'local')
# The kinds run in every place; the others where the array is a global, a
# field of `self` or inside an element of a list.
EVERYWHERE = ('order', 'book', 'listel', 'locked', 'boxed', 'named', 'holder', 'wide', 'iwide')
ROUTES = ('fnvalue', 'iface', 'callee')
TARGETS = ('own', 'next', 'prev')
WHOLE = ('all', 'pop', 'clear', 'push', 'listgrow')


def effect_of(kind, change, place='global', container='fixed'):
    # an array taken by value is the function's own where its elements can
    # be copied for the call: the change is made to the caller's
    drop, changes = EFFECTS[kind]
    if place == 'byvalue':
        # (a lock is shared, like a handle; a value with a `Box` is never
        # copied: the function is lent the caller's, which the call holds,
        # so the change stops whatever element it names)
        if changes.get(change) == 'behind' and kind in ('locked', 'rwlocked'):
            return 'behind'
        # (so is one whose elements are or own a list or a map, #2430: the
        # call pins the buffers of every element, and a write inside a list
        # that an object owns stops as well, #2876. A write inside a list
        # that is the element itself is read, as it is without the call)
        if kind in ('order', 'book', 'mapel', 'listel'):
            e = changes.get(change)
            if change in ('all', 'pop', 'clear') or e in ('drop', 'stop'):
                return 'held'
            if kind == 'order' and e == 'behind':
                return 'written'
            return e or 'keep'
        if kind == 'boxed' and (change in ('all', 'pop', 'clear') or changes.get(change) == 'drop'):
            return 'held'
        # (an element with a drop block or a lock and no list is not
        # copied by the call either: the function is lent the caller's,
        # guarded where it lies, and the release of an element stops at
        # the guard of the call, #2390. Where the elements hold no lock
        # the whole vector may be assigned or emptied: the loop goes on
        # reading the caller's, its strings counted, and after a
        # `clear()` the next round is stopped by the bound)
        if kind == 'locked' and (change in ('all', 'pop', 'clear') or changes.get(change) == 'drop'):
            return 'guard'
        if kind == 'named' and changes.get(change) == 'drop':
            return 'guard'
        # (an array of objects declared `nocopy` is lent as the bytes it
        # had at the call, #2420, and its objects are recorded where the
        # caller keeps them: one that is changed there, or replaced or
        # released with the whole array, stops the program)
        if kind == 'named' and change in ('label', 'all', 'clear', 'pop'):
            return 'changed'
        return 'keep'
    if change == 'pop' and kind in HELD:
        return 'guard'
    if change in ('all', 'pop', 'clear'):
        return drop
    if change in ('push', 'listgrow'):
        return 'keep'
    e = changes[change]
    return drop if e == 'drop' else e


def program(kind, container, place, route, change, target, exit_):
    decls, ty, mk, read, _, changes = LIST_KINDS[kind]
    aty = f'[{ty}; {N}]' if container == 'fixed' else f'[{ty}; <= {N + 1}]'
    lit = '[' + ', '.join(mk.format(i=i + 1) for i in range(N)) + ']'
    lst = {'global': 'garr', 'self': 'store.xs', 'handle': 'store.inner.xs',
           'inlist': 'store.rows[0].xs', 'param': 'given', 'byvalue': 'given',
           'local': 'xs'}[place]
    at = f'{lst}[t]'
    v = '(10 + i)'
    if change == 'all':
        stmt = f'{lst} = [' + ', '.join(mk.format(i=f'({v} + {k * 20})') for k in range(N)) + ']'
    elif change == 'pop':
        stmt = f'if {lst}.len() > 0 {{ {lst}.pop() }}'
    elif change == 'clear':
        stmt = f'{lst}.clear()'
    elif change == 'push':
        stmt = f'if {lst}.len() < {N + 1} {{ {lst}.push({mk.format(i=v)}) }}'
    elif change == 'listgrow':
        stmt = 'for k in range(40) { store.rows.push(Shelf()) }'
    else:
        stmt = changes[change][0].format(at=at, v=v)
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
object Shelf {{
    var xs: {aty}
    init() {{ self.xs = {lit} }}
}}
object Store {{
    var xs: {aty}
    var inner: shared Shelf
    var rows: [Shelf]
    var hook: func(Int) -> Void
    var agent: Agent
    init() {{
        self.xs = {lit}
        self.inner = shared Shelf()
        self.rows = [Shelf()]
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
    # `statements;;expression`: what is run before the value is printed.
    pre, _, read = read.rpartition(';;')
    pre = f'            {pre}\n' if pre else ''
    pick = {'own': 'val t = i', 'next': f'val t = (i + 1) % {N}', 'prev': 'val t = i - 1'}[target]
    guard = 'if t >= 0 { ' if target == 'prev' else ''
    close = ' }' if target == 'prev' else ''
    out.append(f'''    func run({params}) -> Int {{
        var i = 0
{local}        for x in {over} {{
            {call}
            i = i + 1
{tail}{pre}            println("{{{read}}}")
        }}
        return 1
    }}
}}
var store = Store()
var garr: {aty} = {lit}
var given: {aty} = {lit}
{'func change(i: Int) {}' if place == 'local' else ''}
func {'change_in(var xs: ' + aty + ', i: Int)' if place == 'local' else 'change(i: Int)'} {{
    {pick}
    {guard}{stmt}{close}
}}
func main() {{
    {'' if place == 'local' else 'store.hook = change'}
    println("{{store.run({'given' if place in ('param', 'byvalue') else ''})}}")
}}''')
    return '\n'.join(x for x in out if x) + '\n'


def behind_value(kind, change, base, v):
    if (kind, change) in PARTS:
        return PARTS[(kind, change)](v, base)
    if kind == 'order':
        return name_len(base) * 1000 + v
    return name_len(v)


def target_of(target, r):
    """The element round r changes, or None."""
    if target == 'own':
        return r
    if target == 'next':
        return (r + 1) % N
    return r - 1 if r >= 1 else None


def expected(kind, change, target, exit_, place='global', container='fixed'):
    """(lines printed, stopped): every round reads the copy the loop took."""
    model = LIST_KINDS[kind][4]
    effect = effect_of(kind, change, place, container)
    whole = change in WHOLE
    lines = []
    done = None
    behind = {}
    for r in range(N):
        if effect == 'bounds' and r >= 1:
            return lines, True
        # the change of this round, before anything is printed
        t = None if whole else target_of(target, r)
        if effect in ('held', 'guard', 'changed', 'written') and (whole or t is not None):
            return lines, True
        if effect in ('stop', 'taken', 'drops'):
            # what the copy has pinned, and what the loop guards: the
            # elements no round has ended for
            if whole or (t is not None and t >= r):
                return lines, True
        elif effect == 'behind' and t is not None:
            behind[t] = 10 + r
        i = r + 1
        if exit_ == 'continue' and i == 1:
            continue
        if exit_ == 'break' and i == 2:
            break
        if exit_ == 'return' and i == 2:
            done = 0
            break
        if r in behind:
            lines.append(str(behind_value(kind, change, r + 1, behind[r])))
        else:
            lines.append(str(model(r + 1)))
    lines.append(str(1 if done is None else done))
    return lines, False


def cases():
    for kind in EFFECTS:
        places = PLACES if kind in EVERYWHERE else ('global', 'self', 'inlist')
        for container in CONTAINERS:
            changes = list(EFFECTS[kind][1]) + ['all']
            if container == 'bounded':
                changes += ['pop', 'clear', 'push']
            for place in places:
                for change in changes + (['listgrow'] if place == 'inlist' else []):
                    for route in ROUTES:
                        if place == 'local' and route != 'callee':
                            continue
                        # through an interface where the array is a field
                        # of the object that loops
                        if route == 'iface' and place != 'self':
                            continue
                        for target in TARGETS:
                            # the target matters only where one element is named
                            if target != 'own' and change in WHOLE:
                                continue
                            for exit_ in ('end', 'break', 'continue', 'return'):
                                # every way out for the plain replacement
                                # of an element; the others run to the end
                                if exit_ != 'end' and (change != 'elem' or place not in ('global', 'self')):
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
    want, stops = expected(kind, change, target, exit_, place, container)
    said = {'guard': GUARD, 'bounds': (BOUND,), 'taken': (TAKEN,), 'changed': (CHANGED,), 'written': (WRITTEN,), 'drops': DROPS}.get(effect_of(kind, change, place, container), (PIN,))
    leaks = 'none' if stops else 'definite,indirect'
    p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                        f'--errors-for-leak-kinds={leaks}', exe],
                       capture_output=True, text=True, timeout=600, cwd=work)
    os.remove(exe)
    got = p.stdout.split('\n')[:-1]
    bad = None
    if ('Invalid ' in p.stderr or p.returncode == 77 or
            ('definitely lost' in p.stderr and leaks != 'none')):
        bad = 'memory error:\n' + p.stderr[:900]
    elif stops:
        if not (p.returncode in (134, -6) and any(m in p.stderr for m in said)):
            bad = f'expected the pin to stop it (exit {p.returncode}):\n{p.stdout[-300:]}{p.stderr[:600]}'
        elif got != want:
            bad = f'printed {got} before the pin stopped it, expected {want}'
    elif p.returncode != 0:
        bad = f'exit {p.returncode}:\n{p.stderr[:900]}'
    elif got != want:
        bad = f'printed {got} expected {want}'
    if bad is None:
        return tag, 'stop' if stops else 'ok', ''
    return (tag, 'unkept', bad) if expect_unkept else (tag, 'fail', bad)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, expect_unkept, listing, kinds = 4, 1, None, False, False, None
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--kinds':
            kinds = args[i + 1].split(','); i += 2
        elif args[i] == '--expect-unkept':
            expect_unkept = True; i += 1
        elif args[i] == '--list':
            listing = True; i += 1
        else:
            print(f'unknown argument {args[i]}')
            return 2
    todo = [c for n, c in enumerate(cases()) if n % stride == 0 and (not only or only in '_'.join(c))
            and (not kinds or c[0] in kinds)]
    if listing:
        for c in todo:
            print('_'.join(c))
        return 0
    try:
        subprocess.run(['valgrind', '--version'], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        print('for_array_pins_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'unkept': 0, 'fail': 0}
    by_kind = {}
    failed = []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, expect_unkept), todo):
            counts[status] += 1
            if status in ('unkept', 'fail'):
                k = tag.split('_')[0]
                by_kind[k] = by_kind.get(k, 0) + 1
                if len(failed) < 12 or '--all-failures' in os.environ.get('MATRIX_FLAGS', ''):
                    failed.append((tag, status, detail))
    for tag, status, detail in failed:
        if status == 'fail' or expect_unkept:
            print(f'{status.upper()} {tag}: {detail}')
    summary = (f'{len(todo)} programs: {counts["ok"]} read what the loop copied, '
               f'{counts["stop"]} stopped at the pin or the guard of the loop')
    if expect_unkept:
        print(f'for_array_pins_matrix with a compiler from before the pins: {summary}, '
              f'{counts["unkept"]} with a memory error, another value or no stop {sorted(by_kind.items())}')
        return 0
    if counts['fail']:
        print(f'FAIL: for_array_pins_matrix: {counts["fail"]} of {summary} {sorted(by_kind.items())}')
        return 1
    print(f'for_array_pins_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
