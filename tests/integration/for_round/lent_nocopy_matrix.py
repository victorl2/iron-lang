#!/usr/bin/env python3
"""A call that is lent the variable of a loop by value never reads an object
declared `nocopy` as it was before a change in place, wherever the element
of the loop is by then (#3042), also through a view (#3105).

A value that holds an object declared `nocopy` is given to a by-value
parameter as the bytes it had, and the object is recorded for the call where
the caller keeps it, so that changing it there stops the program (#2420).
The variable of a loop over an array of fixed size or a bounded vector is
read out of a copy of the array; the record was taken on the variable, which
nothing changes, and the callee was shown a closed connection as open. The
element is not always where the round has it either: the array may have been
reversed, a bounded vector may have gained or lost elements, a list the
array lies in may have grown, and the element may have been replaced.

Every program looks its elements up by a number of their own, so the model
is one sentence: the program stops when the object the callee was given is
the one that is changed under the call (or released there), and runs
otherwise.

  kind    how the object lies in what is lent: a field (`direct`), a field
          of an object of a concrete type with methods (`conc`), a field of
          a field (`nested`), an optional field (`opt`), an array of fixed
          size in a field (`vec`), a part of the variable (`part`), an
          optional element narrowed by a null check (`optel`) and a part of
          one (`optpart`), an object
          whose class has a `drop` block (`drop`), one that owns nothing
          (`number`), an object given to a parameter of interface type
          (`conv`), the object itself given to one (`self`); `each` and
          `eachpart` (and `eachnumber`, of an object that owns nothing)
          are `direct` and `part` in the function of a
          `forEach`, whose call is itself lent the element
  cont    a growable list (as the measure: only with `none`), an array of
          fixed size, a bounded vector, a list kept in columns (`soa`), a
          list in rows whose type another list keeps in columns (`rows`)
  loc     where it is: a field of a global (`global`), of `self`, behind a
          `shared` handle, in an element of a growable list (`elem`) or of
          one kept in columns (`column`, for three kinds), a
          `var` parameter, in the variable of a loop over a list
          (`inlist`) or over an array (`inarray`)
  before  what the round does before the call: nothing, `reverse()`, an
          element inserted in front, the first element removed (where the
          round reads another one), the list around it grown, the element
          replaced, the object in it replaced
  target  what the callee's function value changes: the element the callee
          was given (`own`), the other one (`other`), what is in the place
          of the element after it was replaced (`new`); `release` replaces
          the element itself under the call
  through absent for the loops above; the same loop over a view of the
          array (#3105): made in the header (`view`), held in a `val`
          (`held`), given to a function (`given`). Such a loop reads each
          element where it is, so the round leaves the loop after the call
  where   absent for a call in the round itself; the call in a lambda that
          captures the variable (`lambda`), in a lambda in that one
          (`nested`), in a task (`task`), and the loop itself in a lambda
          that captures the variable of the loop around it (`loop`, for
          `inlist` and `inarray`) (#3107)

  lent_nocopy_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                        [--stride N] [--start N] [--valgrind]
                        [--expect-stale]

The options are those of nocopy_matrix.py; `--start` names the first program
of a stride, so that parts of the matrix run side by side.
"""
import itertools
import os
import shutil
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nocopy_matrix  # noqa: E402

REMOVED = 'remove() of an element that is in use'
RELEASED = 'a part of a value that is in use was released'
GUARDED = 'cannot be replaced, dropped or moved out until the round is'
CONN = '''nocopy object Conn {
    var name: String
    init(i: Int) { self.name = "connection number {i} long enough for the heap" }
    func shut() { self.name = "closed {self.name}" }
    readonly func text() -> String { return self.name }
'''
NUMBER = '''nocopy object Conn {
    var id: Int
    var open: Bool
    init(i: Int) {
        self.id = i
        self.open = true
    }
    func shut() { self.open = false }
    readonly func text() -> String { return "{self.id} {self.open}" }
}
'''
LINK = '''interface Link {
    readonly func state() -> String
}
object Udp impl Link {
    var k: Int
    init(i: Int) { self.k = i }
    readonly func state() -> String { return "udp" }
}
var spare: Link = Udp(1)
'''
H = '''object H {
    var c: Conn
    var n: Int
    init(i: Int) {
        self.c = Conn(i)
        self.n = i
    }
}
'''
# kind -> (declarations, element type, parameter type, what is lent, read of
#          the parameter, change of the element {at}, read of the element,
#          statement that replaces the object in {at}, or None)
KINDS = {
    'direct': (H, 'H', 'H', 'x', 'p.c.text()', '{at}.c.shut()', '{at}.c.text()', '{at}.c = Conn(77)'),
    'conc': ('''object H {
    var c: Conn
    var n: Int
    init(i: Int) {
        self.c = Conn(i)
        self.n = i
    }
    func close() { self.c.shut() }
    readonly func st() -> String { return self.c.text() }
}
''', 'H', 'H', 'x', 'p.st()', '{at}.close()', '{at}.st()', '{at}.c = Conn(77)'),
    'nested': (H.replace('object H', 'object I') + '''object H {
    var note: String
    var h: I
    var n: Int
    init(i: Int) {
        self.note = "note {i}"
        self.h = I(i)
        self.n = i
    }
}
''', 'H', 'H', 'x', 'p.h.c.text()', '{at}.h.c.shut()', '{at}.h.c.text()', '{at}.h = I(77)'),
    'part': (H.replace('object H', 'object I') + '''object H {
    var note: String
    var h: I
    var n: Int
    init(i: Int) {
        self.note = "note {i}"
        self.h = I(i)
        self.n = i
    }
}
''', 'H', 'I', 'x.h', 'p.c.text()', '{at}.h.c.shut()', '{at}.h.c.text()', '{at}.h.c = Conn(77)'),
    'opt': ('''object H {
    var c: Conn?
    var n: Int
    init(i: Int) {
        self.c = Conn(i)
        self.n = i
    }
    func close() {
        if self.c != null { self.c.shut() }
    }
    readonly func st() -> String {
        if self.c != null { return self.c.text() }
        return "none"
    }
}
''', 'H', 'H', 'x', 'p.st()', '{at}.close()', '{at}.st()', '{at}.c = Conn(77)'),
    'vec': ('''object H {
    var n: Int
    var cs: [Conn; 2]
    init(i: Int) {
        self.n = i
        self.cs = [Conn(i + 40), Conn(i)]
    }
}
''', 'H', 'H', 'x', 'p.cs[1].text()', '{at}.cs[1].shut()', '{at}.cs[1].text()', '{at}.cs[1] = Conn(77)'),
    'conv': (LINK + H.replace('object H', 'object H impl Link').replace('''        self.n = i
    }
''', '''        self.n = i
    }
    readonly func state() -> String { return self.c.text() }
'''), 'H', 'Link', 'x', 'p.state()', '{at}.c.shut()', '{at}.c.text()', '{at}.c = Conn(77)'),
    'self': (LINK + '''nocopy object H impl Link {
    var n: Int
    var name: String
    init(i: Int) {
        self.n = i
        self.name = "connection number {i} long enough for the heap"
    }
    func shut() { self.name = "closed {self.name}" }
    readonly func state() -> String { return self.name }
}
''', 'H', 'Link', 'x', 'p.state()', '{at}.shut()', '{at}.state()', None),
}
KINDS['drop'] = KINDS['direct']
KINDS['number'] = KINDS['direct']
KINDS['optel'] = (KINDS['conc'][0] + '''func oid(e: H?) -> Int {
    if e != null { return e.n }
    return -1
}
func oclose(var e: H?) {
    if e != null { e.close() }
}
func ost(e: H?) -> String {
    if e != null { return e.st() }
    return "none"
}
''', 'H', 'H', 'x', 'p.st()', 'oclose({at})', 'ost({at})', None)
KINDS['optpart'] = (KINDS['part'][0] + '''func oid(e: H?) -> Int {
    if e != null { return e.n }
    return -1
}
func oclose(var e: H?) {
    if e != null { e.h.c.shut() }
}
func ost(e: H?) -> String {
    if e != null { return e.h.c.text() }
    return "none"
}
''', 'H', 'I', 'x.h', 'p.c.text()', 'oclose({at})', 'ost({at})', None)
KINDS['each'] = KINDS['direct']
KINDS['eachpart'] = KINDS['part']
KINDS['eachnumber'] = KINDS['direct']
OPTIONAL = ('optel', 'optpart')
STAGES = ('each', 'eachpart', 'eachnumber')
# `soa`: a list kept in columns; `rows`: a list in rows of a type that another
# list of the program keeps in columns (#3107)
LISTS = ('list', 'soa', 'rows')
CONTS = ('list', 'array', 'bvec', 'soa', 'rows')
LOCS = ('global', 'self', 'shared', 'elem', 'column', 'param', 'inlist', 'inarray')
BEFORES = ('none', 'reverse', 'insert', 'remove', 'grow', 'replace', 'object')
TARGETS = ('own', 'other', 'new', 'release')


# where -> what is written around the call
CALL_IN = {
    'round': ('', ''),
    'loop': ('', ''),
    'lambda': ('run(func() { ', ' })'),
    'nested': ('run(func() { run(func() { ', ' }) })'),
    'task': ('val t = spawn("t") { ', ' }\n                await t'),
}


def program(kind, cont, loc, before, target, through='name', where='round'):
    decl, ety, pty, lent, rd, change, truth, swap = KINDS[kind]
    optel = kind in OPTIONAL
    ty = ety + '?' if optel else ety
    cty = {'list': f'[{ty}]', 'rows': f'[{ty}]', 'soa': f'[{ty}, layout: soa]', 'array': f'[{ty}; 2]', 'bvec': f'[{ty}; <= 4]'}[cont]
    # where main finds the array, and where the loop does
    there = {'shared': 'g.inner.xs', 'elem': 'gs[0].xs', 'column': 'gs[0].xs', 'inlist': 'gs[0].xs',
             'inarray': 'g.boxes[0].xs'}.get(loc, 'g.xs')
    here = {'self': 'self.xs', 'param': 'xs', 'inlist': 'o.xs', 'inarray': 'o.xs'}.get(loc, there)
    conn = NUMBER if kind in ('number', 'eachnumber') else CONN + ('    drop { drops = drops + 1 }\n' if kind == 'drop' else '') + '}\n'

    def at_id(name, params, ret, body, other):
        """A function that finds the element with the number `id`."""
        number = f'oid({there}[i])' if optel else f'{there}[i].n'
        step = f'''        if {number} == id {{
            {body.format(at=f'{there}[i]')}
        }}
'''
        return f'''func {name}({params}){ret} {{
    for i in range({there}.len()) {{
{step}    }}
{other}}}
'''

    helpers = at_id('chg', 'id: Int', '', change + '\n            return', '')
    helpers += at_id('truth', 'id: Int', ' -> String', f'return {truth}', '    return "gone"\n')
    helpers += at_id('put', 'id: Int', '',
                     f'{there}[i] = {ety}(50 + id)' + '\n            return', '')
    if swap and not optel:
        helpers += at_id('swap', 'id: Int', '', swap + '\n            return', '')
    first = {'none': '', 'reverse': f'{there}.reverse()', 'insert': f'{there}.insert(0, {ety}(9))',
             'remove': f'val gone = {there}.remove(0)', 'replace': 'put(x.n)', 'object': 'swap(x.n)',
             'grow': '\n                '.join(['for k in range(40) { gs.push(Holder(100 + k)) }'])}[before]
    helpers += f'''func before(id: Int) {{
    {first.replace('x.n', 'id')}
}}
'''
    first = 'before(x.n)' if first else ''
    act = {'own': 'chg(id)', 'other': 'chg(3 - id)',
           'new': 'chg(50 + id)' if before == 'replace' else 'chg(id)', 'release': 'put(id)'}[target]
    # A removed element leaves one: only the round of the second one runs
    # the change and the call.
    when = 'x.n == 2' if before == 'remove' else 'x.n == 1'
    inner = f'''if {when} {{
                {first}
                val id = x.n
                {CALL_IN[where][0]}val got = use({lent}, func() {{ {act} }})
                println("R {{got}} T {{{'was' if before in ('replace', 'object') else 'truth(id)'}}}"){CALL_IN[where][1]}
            }}'''
    if before in ('replace', 'object'):
        inner = inner.replace('                val id', '                val was = truth0\n                val id')
        inner = inner.replace(f'                {first}', f'                val truth0 = truth(x.n)\n                {first}', 1)
    if through != 'name':
        # (the view reads its elements where they are: a later round may
        # read the same one again once they changed places)
        inner = inner[:-len('            }')] + '                break\n            }'
    if optel:
        inner = 'if x != null { ' + inner + ' }'
    head, tail = (f'{here}.forEach(func(x: {ty})', '})') if kind in STAGES else (f'for x in {here}', '}')
    loop = f'''        {head} {{
            {inner}
        {tail}
'''
    given = ''
    if through == 'view':
        loop = loop.replace(f'for x in {here}', f'for x in {here}.view()')
    elif through == 'held':
        loop = f'        val v = {here}.view()\n' + loop.replace(f'for x in {here}', 'for x in v')
    elif through == 'given':
        given = f'func look(v: View[{ty}]) {{\n' + loop.replace(f'for x in {here}', 'for x in v') + '}\n'
        loop = f'        look({here}.view())\n'
    if where == 'loop':
        loop = f'        run(func() {{\n{loop}        }})\n'
    if loc == 'inlist':
        loop = f'        for o in gs {{\n{loop}        }}\n'
    if loc == 'inarray':
        loop = f'        for o in g.boxes {{\n{loop}        }}\n'
    run = {'self': '        g.run()\n', 'param': '        runp(g.xs)\n'}.get(loc, loop)
    columns = f'var columns: [{ty}, layout: soa] = []\n' if cont == 'rows' else ''
    return f'''var drops: Int = 0
{conn}{decl}object Holder {{
    var pad: Int
    var xs: {cty}
    init(b: Int) {{
        self.pad = b
        self.xs = [{ety}(b + 1), {ety}(b + 2)]
    }}
}}
object G {{
    var xs: {cty}
    var inner: shared Holder
    var boxes: [Holder; 2]
    init() {{
        self.xs = [{ety}(1), {ety}(2)]
        self.inner = shared Holder(0)
        self.boxes = [Holder(0), Holder(20)]
    }}
    func run() {{
{loop if loc == 'self' else ''}    }}
}}
var g = G()
{columns}var gs: [Holder{', layout: soa' if loc == 'column' else ''}] = [Holder(0), Holder(20)]
{helpers}func run(f: func() -> Void) {{ f() }}
func use(p: {pty}, f: func() -> Void) -> String {{
    f()
    return {rd}
}}
{given}{f"func runp(var xs: {cty}) {{{chr(10)}{loop}}}{chr(10)}" if loc == 'param' else ''}func main() {{
    if true {{
{run}    }}
    println("end")
}}
'''


def expected(kind, cont, loc, before, target, through='name', where='round'):
    if kind == 'drop' and before in ('replace', 'object'):
        return 'guarded'        # the round keeps an object with a `drop` block (#2398)
    if kind == 'drop' and before == 'remove' and loc in ('inlist', 'inarray'):
        return 'removed'        # and here it does not let it leave the vector
    if kind in STAGES and loc == 'column' and before == 'grow':
        return 'pin'            # nor does a list in columns grow while its row is lent
    if kind == 'eachnumber' and cont != 'list':
        return 'stop'           # the stage records the whole array: any change in it stops
    if kind in STAGES and before == 'remove':
        return 'removed'        # nothing leaves the vector under a stage (#2390)
    if kind in STAGES and before in ('replace', 'object'):
        return 'stop'           # the function of the stage is lent the element
    if target == 'release':
        return 'stop'
    if target == 'own':
        return 'ok' if before in ('replace', 'object') else 'stop'
    return 'ok'


def allowed(kind, cont, loc, before, target, through='name'):
    if cont in LISTS and before != 'none':
        return False        # the loop pins the list
    if cont in ('soa', 'rows') and (kind in OPTIONAL + STAGES or loc == 'column' or
                                    (through != 'name' and cont == 'soa')):
        return False        # (a view of a list in columns: #2368)
    if before in ('insert', 'remove') and cont != 'bvec':
        return False
    if loc == 'column' and kind not in ('direct', 'part', 'eachpart'):
        return False
    if before == 'grow' and loc not in ('elem', 'column'):
        return False
    if before == 'object' and (KINDS[kind][7] is None):
        return False
    if target == 'new' and before not in ('replace', 'object'):
        return False
    if before == 'remove' and target == 'other':
        return False        # it is gone
    if before == 'object' and target == 'own':
        return False        # what is there is the new object
    if before in ('replace', 'object') and target == 'release':
        return False
    return True


def combos():
    for c in itertools.chain(by_name(), by_view(), by_capture()):
        # A part of the variable of a loop over a list in columns, lent by
        # the function that has the loop, is the part of the loop's copy:
        # #3106. A lambda that captured the variable records it.
        if c[0] == 'part' and c[1] == 'soa' and (len(c) < 7 or c[6] == 'loop'):
            continue
        yield c


def by_capture():
    """The same with the variable captured (#3107)."""
    for c in itertools.chain(by_name(), by_view()):
        kind, cont, loc, before, target = c[:5]
        through = c[5] if len(c) > 5 else 'name'
        if kind in STAGES:
            continue        # (the function of a stage has a parameter)
        for where in ('lambda', 'nested', 'task', 'loop'):
            if where == 'loop' and (loc not in ('inlist', 'inarray') or through == 'given'):
                continue
            yield (kind, cont, loc, before, target, through, where)


def by_view():
    """The same through a view: of the array in the header of the loop, held
    in a `val`, given to a function."""
    for c in itertools.product(KINDS, CONTS, LOCS, BEFORES, TARGETS, ('view', 'held', 'given')):
        kind, cont, loc, before, target, through = c
        if kind in STAGES or not allowed(kind, cont, loc, before, target, through):
            continue
        if loc == 'shared' and through != 'given':
            continue        # a view behind a handle is refused (E0370)
        yield c


def by_name():
    for c in itertools.product(KINDS, CONTS, LOCS, BEFORES, TARGETS):
        kind, cont, loc, before, target = c
        if allowed(*c):
            yield c


def classify(out, err, rc):
    if GUARDED in err:
        return 'guarded', ''
    if REMOVED in err:
        return 'removed', ''
    # (what is replaced under the call is released there, or changed)
    if RELEASED in err:
        return 'stop', ''
    return nocopy_matrix.classify(out, err, rc)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 4
    stride = int(args[args.index('--stride') + 1]) if '--stride' in args else 1
    start = int(args[args.index('--start') + 1]) if '--start' in args else 0
    only = args[args.index('--only') + 1] if '--only' in args else ''
    valgrind = '--valgrind' in args
    expect_stale = '--expect-stale' in args
    cases = [('_'.join(c), program(*c), expected(*c)) for c in combos()]
    cases = [c for c in cases if only in c[0]][start::stride]
    if '--list' in args:
        for name, _, want in cases:
            print(name, want)
        print(f'{len(cases)} programs')
        return 0
    if valgrind and not shutil.which('valgrind'):
        print('for_round_lent_nocopy_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    failed, stale = [], []
    with ThreadPoolExecutor(jobs) as ex:
        for name, verdict, note in ex.map(
                lambda c: nocopy_matrix.run_one(ironc, work, c[0], c[1], c[2], valgrind, classify), cases):
            if verdict == 'stale':
                stale.append((name, note))
            elif verdict == 'fail':
                failed.append((name, note))
    for name, note in failed[:400]:
        print(f'FAIL {name}: {note}')
    if not expect_stale:
        for name, note in stale[:400]:
            print(f'STALE {name}: {note}')
    print(f'{len(cases)} programs, {len(stale)} show the object as it was, {len(failed)} other failures')
    if not cases or (failed and not expect_stale) or (stale and not expect_stale):
        print('for_round_lent_nocopy_matrix FAILED')
        return 1
    print('for_round_lent_nocopy_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
