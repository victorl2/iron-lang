#!/usr/bin/env python3
"""A `for` loop over objects that hold an interface value, started inside a
method of one of those interface values (#2504).

`hs[0].it.sweep()` loops over `hs` and replaces a part of `self`, so the
element of one round is the object the method is running on. The variable of
the loop reads the value the round started with (manual 6.9.7, "The loop
variable kept in compiled code"); a part that is never copied stops the
program instead. cell_matrix.py holds the same rule against a change made
from outside; here the receiver is pinned and lent while the rounds run.

One program for every combination of

  kind    where the interface value lies in the element: a field (`field`),
          an optional field (`opt`), a fixed array in a field (`vec`), an
          object in a field (`nested`), a field of the implementor of another
          interface (`frame`), a list in a field (`cells`)
  part    what the method replaces: a String (`str`), a function value
          (`fn`), a shared handle (`rc`), an object with a String (`obj`),
          an optional String (`ostr`), an array of Strings (`arr`), a list
          (`list`), a map (`map`), an object with a `drop` block (`drop`),
          a StringBuilder (`sb`)
  loop    a global list (`list`), one behind a shared handle (`handle`), a
          view (`view`), a slice (`slice`), a `shared` list (`shared`), a fixed array (`array`), a
          bounded vector (`bvec`), a list parameter (`param`)
  route   the part is replaced by a statement of the method (`self`), by a
          method it calls on itself (`call`), or by a function given the
          part as a `var` parameter (`var`)
  layout  the implementor lies in the interface value (`small`), is the only
          one (`only`), or lies in a cell of its own (`cell`)
  recv    the method runs on the element of the first round or of the second

With the checker on the call is `E0377`, except for `cells`: what lies
behind a list in the element is not in the variable, which reads it where
it is. Built with the checker off, each runs under valgrind without a
memory error and prints the lines of the model, or stops at its panic.

  own_method_matrix.py IRONC WORKDIR [-j N] [--stride N] [--offset K]
                       [--only SUBSTRING] [--check-only]

The whole matrix is 8640 programs; a stride that shares no factor with 2,
3 and 5 takes some of every pair of the axes.
"""
import argparse
import itertools
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

KINDS = {
    # kind -> (type of the field, its value, the path to the interface value)
    'field': ('Shape', 'IMPL(k)', '.it'),
    'opt': ('Shape?', 'IMPL(k)', '.it'),
    'vec': ('[Shape; 2]', '[IMPL(k + 50), IMPL(k)]', '.it[1]'),
    'nested': ('Mid', 'Mid(k)', '.it.s'),
    'frame': ('Outer', 'Frame(k)', '.it'),
    'cells': ('[Shape]', '[IMPL(k + 50), IMPL(k)]', '.it[1]'),
}
PARTS = {
    # part -> (type, a new value of id {n}, a read as a String, kept or the panic)
    'str': ('String', 'name({n})', 'self.p', None),
    'fn': ('func() -> String', 'maker({n})', 'self.p()', None),
    'rc': ('shared Node', 'shared Node({n})', 'self.p.tag', None),
    'obj': ('Own', 'Own({n})', 'self.p.tag', None),
    'ostr': ('String?', 'name({n})', 'orempty(self.p)', None),
    'arr': ('[String; 2]', '[name({n}), name({n})]', 'self.p[1]', None),
    'list': ('[String]', '[name({n}), name({n})]', 'self.p[1]', 'list'),
    'map': ('Map[Int, String]', 'table({n})', 'orempty(self.p.get(1))', 'map'),
    'drop': ('Res', 'Res({n})', 'self.p.tag', 'drop'),
    'sb': ('StringBuilder', 'built({n})', '"{self.p.len()}"', 'sb'),
}
LOOPS = {
    # loop -> (type of the container, what the method loops over)
    'list': ('[H]', 'hs'),
    'handle': ('shared Store', 'hs.xs'),
    'view': ('[H]', 'hs.view()'),
    'slice': ('[H]', 'hs.view().slice(0, 2)'),
    'shared': ('shared [H]', 'hs'),
    'array': ('[H; 2]', 'hs'),
    'bvec': ('[H; <=4]', 'hs'),
    'param': ('[H]', 'given'),
}
ROUTES = {
    'self': 'self.p = {v}',
    'call': 'self.put(100 + i)',
    'var': 'assign(self.p, 100 + i)',
}
# What ends a program that replaces a part the round reads and cannot keep.
RELEASED = 'an element that a for loop is reading was released'
PANICS = {
    'list': ['list changed while a pointer to one of its elements is in use'],
    'map': ['list changed while a pointer to one of its elements is in use'],
    'drop': [RELEASED],
    # (a builder replaced by a statement, or through a pointer to its object)
    'sb': [RELEASED, 'an object that is in use was changed'],
}
LAYOUTS = ('small', 'only', 'cell')
ARRAYS = ('array', 'bvec')
PAD = 'abcdefghijkl'


def text(i):
    return f'name number {i} long enough for the heap'


def direct(kind):
    path = KINDS[kind][2]
    if kind == 'opt':
        return 'if h.it != null { println(h.it.label()) }'
    return f'println(h{path}.label())'


BUILT = '''func built(i: Int) -> StringBuilder {
    var b = StringBuilder()
    b.push_str(name(i))
    return b
}
'''
RES = '''var drops: Int = 0
object Res {
    var tag: String
    init(i: Int) { self.tag = name(i) }
    drop { drops += 1 }
}
'''


def implementor(kind, name, big, part, loop, route):
    ty, make, read, _ = PARTS[part]
    give = 'given: [H]' if loop == 'param' else ''
    return f'''object {name} impl Shape {{
    var p: {ty}
{"".join(f"    var {c}: Int{chr(10)}" for c in PAD) if big else ""}    init(k: Int) {{
        self.p = {make.format(n='k')}
{"".join(f"        self.{c} = 0{chr(10)}" for c in PAD) if big else ""}    }}
    readonly func label() -> String {{ return {read} }}
    func put(n: Int) {{ self.p = {make.format(n='n')} }}
    func sweep({give}) {{
        var i = 0
        for h in {LOOPS[loop][1]} {{
            {ROUTES[route].format(v=make.format(n='100 + i'))}
            {direct(kind)}
            println(show(h))
            i = i + 1
        }}
    }}
}}
'''


def program(kind, part, loop, route, layout, recv):
    ty, make, _, _ = PARTS[part]
    fty, fmake, path = KINDS[kind]
    impl = 'Dot' if layout == 'small' else 'Wide'
    other = {'small': 'Wide', 'only': None, 'cell': 'Dot'}[layout]
    fmake = fmake.replace('IMPL', impl)
    at = ('hs.xs' if loop == 'handle' else 'hs') + f'[{recv}]'
    give = 'hs' if loop == 'param' else ''
    takes = 'given: [H]' if loop == 'param' else ''
    pass_on = 'given' if loop == 'param' else ''
    cty = LOOPS[loop][0]
    init = {'handle': 'shared Store()', 'shared': 'shared [H(1), H(2)]'}.get(loop, '[H(1), H(2)]')
    decls = implementor(kind, impl, impl == 'Wide', part, loop, route)
    if other:
        decls += implementor(kind, other, other == 'Wide', part, loop, route)
        decls += f'var spare: Shape = {other}(9)\n'
    if kind == 'opt':
        show = 'if h.it != null { return h.it.label() }\n    return "none"'
        start = f'{at}.start({give})'
        begin = f'if self.it != null {{ self.it.sweep({pass_on}) }}'
    elif kind == 'frame':
        show = 'return h.it.label()'
        start = f'{at}.it.run({give})'
        begin = ''
    else:
        show = f'return h{path}.label()'
        start = f'{at}{path}.sweep({give})'
        begin = ''
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
func maker(i: Int) -> func() -> String {{
    val s = name(i)
    return func() -> String {{ return s }}
}}
func orempty(s: String?) -> String {{
    if s != null {{ return s }}
    return "none"
}}
func table(i: Int) -> Map[Int, String] {{
    var m: Map[Int, String] = Map()
    m.put(1, name(i))
    return m
}}
{BUILT if part == 'sb' else ''}object Node {{
    var tag: String
    init(i: Int) {{ self.tag = name(i) }}
}}
object Own {{
    var tag: String
    init(i: Int) {{ self.tag = name(i) }}
}}
{RES if part == 'drop' else ''}func assign(var p: {ty}, n: Int) {{ p = {make.format(n='n')} }}
interface Shape {{
    readonly func label() -> String
    func sweep({'given: [H]' if loop == 'param' else ''})
}}
{decls}object Mid {{
    var s: Shape
    init(k: Int) {{ self.s = {impl}(k) }}
}}
interface Outer {{
    readonly func label() -> String
    func run({takes})
}}
object Frame impl Outer {{
    var s: Shape
    init(k: Int) {{ self.s = {impl}(k) }}
    readonly func label() -> String {{ return self.s.label() }}
    func run({takes}) {{ self.s.sweep({pass_on}) }}
}}
object H {{
    var it: {fty}
    init(k: Int) {{ self.it = {fmake} }}
    func start({takes}) {{ {begin} }}
}}
object Store {{
    var xs: [H]
    init() {{ self.xs = [H(1), H(2)] }}
}}
func show(h: H) -> String {{
    {show}
}}
var hs: {cty} = {init}
func main() {{
    {start}
    println("done")
}}
'''


def expected(kind, part, loop, recv):
    """The lines of the run, and the panics one of which ends it (or None).

    `state` is the id each element has. The method changes the element
    `recv` in every round, before the round reads its variable twice.
    """
    state, start, out = [1, 2], [1, 2], []
    stops = PARTS[part][3]
    for r in range(2):
        # The round reads this element, or the copy of an array has still
        # to give it. The interface values of a list in the element are not
        # in the variable: they are read where that list has them.
        read = recv == r or (loop in ARRAYS and recv > r)
        if stops and read and kind != 'cells':
            return out, PANICS[stops]
        seen = start[r] if loop in ARRAYS else state[r]
        state[recv] = 100 + r
        if kind == 'cells':
            seen = state[r]
        line = str(len(text(seen))) if part == 'sb' else text(seen)
        out += [line, line]
    return out + ['done'], None


def check(ironc, src, kind, part, loop):
    """With the checker on the call is E0377, except that what lies behind a
    list in the element is not in the variable (`cells`)."""
    # Other rules refuse some programs of `cells`, and nothing is asked of
    # those: a function value may change every global (`fn`), the list is
    # itself lent to the call (`param`), and a write of any global is
    # taken for a change of what lies behind a global handle (the counter
    # of the `drop` block; listed in #1540).
    if kind == 'cells' and (part == 'fn' or loop == 'param' or
                            (part == 'drop' and loop in ('handle', 'shared'))):
        return ''
    p = subprocess.run([ironc, 'check', src], capture_output=True, text=True, timeout=300)
    log = p.stdout + p.stderr
    if kind == 'cells':
        return '' if p.returncode == 0 else f'refused with the checker on:\n{log[:600]}'
    if p.returncode == 0 or 'E0377' not in log:
        return f'not E0377 with the checker on:\n{log[:600]}'
    return ''


def run_one(ironc, work, case, check_only):
    kind, part, loop, _, _, recv = case
    tag = '_'.join(map(str, case))
    src = os.path.join(work, tag + '.iron')
    exe = os.path.join(work, tag + '.bin')
    with open(src, 'w') as f:
        f.write(program(*case))
    bad = check(ironc, src, kind, part, loop)
    if bad or check_only:
        return tag, bad
    p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe],
                       capture_output=True, text=True, timeout=300, cwd=work)
    if p.returncode:
        return tag, f'does not build:\n{(p.stdout + p.stderr)[:600]}'
    p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                        '--errors-for-leak-kinds=definite,indirect', exe],
                       capture_output=True, text=True, timeout=300, cwd=work)
    os.remove(exe)
    lines, panics = expected(kind, part, loop, recv)
    got = p.stdout.splitlines()
    # (a program that stops leaves what it holds: only an access counts)
    if any(m in p.stderr for m in ('Invalid ', 'uninitialised')) or (not panics and p.returncode == 77):
        return tag, f'memory error:\n{p.stderr[:900]}'
    if panics and (p.returncode == 0 or not any(f'iron: {m}' in p.stderr for m in panics)):
        return tag, f'exit {p.returncode}, expected to stop with one of {panics}: {got} {p.stderr[:600]}'
    if not panics and p.returncode:
        return tag, f'exit {p.returncode}: {got} {p.stderr[:600]}'
    if got != lines:
        return tag, f'printed {got}, expected {lines}'
    return tag, ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--stride', type=int, default=1, help='take every Nth program')
    ap.add_argument('--offset', type=int, default=0, help='start at this one')
    ap.add_argument('--only', default='')
    ap.add_argument('--check-only', action='store_true')
    a = ap.parse_args()
    if not a.check_only and not shutil.which('valgrind'):
        print('for_round_own_method_matrix SKIPPED (no valgrind)')
        return 0
    todo = list(itertools.product(KINDS, PARTS, LOOPS, ROUTES, LAYOUTS, (0, 1)))
    todo = [c for c in todo if a.only in '_'.join(map(str, c))][a.offset::a.stride]
    if not todo:
        print('FAIL: no program chosen')
        return 1
    ironc, work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    os.makedirs(work, exist_ok=True)
    with ThreadPoolExecutor(a.j) as ex:
        bad = [r for r in ex.map(lambda c: run_one(ironc, work, c, a.check_only), todo) if r[1]]
    for tag, why in bad[:12]:
        print(f'FAIL {tag}: {why}')
    if bad:
        print(f'FAIL: for_round_own_method_matrix: {len(bad)} of {len(todo)} programs')
        return 1
    print(f'for_round_own_method_matrix OK ({len(todo)} programs)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
