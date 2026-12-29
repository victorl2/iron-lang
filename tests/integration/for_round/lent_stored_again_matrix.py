#!/usr/bin/env python3
"""A call that is lent the variable of a loop over an array never reads an
object declared `nocopy` as it was before a change in place, where the
element left its array by value and was stored again (#3104).

`pop()`, `remove(i)` and `take()` hand the element to a new owner, and no
store says where it lies next: the runtime knows the object by its value.
Each program loops over an array of fixed size or a bounded vector, moves
what the array lies in, or the element itself, and gives the variable to a
function that runs a change and then reads its parameter. Elements are looked
up by a number of their own in every place the program has, so the model is
one sentence: the program stops when the object that was given is the one
that is changed under the call, and runs otherwise.

  kind     how the object lies in what is lent (`direct`, `conc`, `nested`,
           `part`, `opt`, `vec`: see lent_nocopy_matrix.py), a class with only
           numbers (`number`, `bare`: without a `val`), one with a list and an
           enum (`owner`), an object declared `nocopy` in another
           (`inner`), the object converted to an interface (`conv`), the function of a
           `forEach` (`each`)
  move     how it left and where it went: see MOVES
  between  nothing, or the object changed after it was stored and before
           the call: by a method (`changed`), or a field that owns memory
           assigned through a `var` parameter, which releases what was in
           it (`assigned`)
  target   what the function value changes: the object given (`own`), the
           other one of the array (`other`), one of another array (`far`),
           nothing (`none`); `release` replaces what holds the object
           with another one, `spare` what holds the other one (#3233)

  lent_stored_again_matrix.py IRONC WORKDIR [-j N] [--list]
                   [--only SUBSTRING] [--stride N] [--valgrind] [--expect-stale]

One program for each kind and move; between and target are chosen when it runs.
"""
import itertools
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lent_nocopy_matrix as base  # noqa: E402

CONN = '''nocopy object Conn {
    val id: Int
    var open: Bool
    var name: String
    init(i: Int) {
        self.id = i
        self.open = true
        self.name = "connection number {i} long enough for the heap"
    }
    func shut() { self.name = "closed {self.name}" }
    readonly func text() -> String { return self.name }
}
'''
BARE = '''nocopy object Conn {
    var open: Bool
    var id: Int
    init(i: Int) {
        self.open = true
        self.id = i
    }
    func shut() { self.open = false }
    readonly func text() -> String { return "{self.id} {self.open}" }
}
'''
OWNER = '''enum Mode {
    Off,
    On(String, Int),
}
nocopy object Conn {
    var id: Int
    var log: [Int]
    var mode: Mode
    var last: Float?
    var pair: (Int, String)
    var tail: [Int; 3]
    init(i: Int) {
        self.id = i
        self.log = [i, i]
        self.mode = Mode.On("mode {i} long enough for the heap of it", i)
        self.last = null
        self.pair = (i, "p")
        self.tail = [i, 0, 0]
    }
    func shut() { self.log.push(7) }
    readonly func text() -> String { return "{self.id} {self.log.len()}" }
}
'''
INNER = '''nocopy object Sock {
    var fd: Int
    init(i: Int) { self.fd = i }
    func close() { self.fd = 0 - self.fd }
}
nocopy object Conn {
    var s: Sock
    var name: String
    init(i: Int) {
        self.s = Sock(i)
        self.name = "connection number {i} long enough for the heap"
    }
    readonly func text() -> String { return "{self.s.fd}" }
}
'''
K = base.KINDS
D = K['direct']
KINDS = {k: (CONN, *K[k][:7]) for k in ('direct', 'conc', 'nested', 'part', 'opt', 'vec', 'conv')}
KINDS['number'] = (base.NUMBER, *D[:7])
KINDS['bare'] = (BARE, *D[:7])
KINDS['owner'] = (OWNER, *D[:7])
KINDS['inner'] = (INNER, *D[:5], '{at}.c.s.close()', D[6])
KINDS['each'] = KINDS['direct']
# The object given to a parameter of its own type, or the receiver of a
# method that does not change it (#3106): in a field, and the element itself.
ASK = CONN[:-2] + '''    readonly func ask(f: func() -> Void) -> String {
        f()
        return self.name
    }
}
'''
KINDS['field'] = (CONN, *K['field'][:7])
KINDS['fieldrecv'] = (ASK, *K['field'][:7])
KINDS['itself'] = ('', *K['bare'][:7])
KINDS['itselfrecv'] = KINDS['itself']
OWN_TYPE = ('field', 'fieldrecv', 'itself', 'itselfrecv')
# what `assigned` does to the object
RENAME = 'c.name = "renamed {c.name}"'
ASSIGN = {CONN: RENAME, BARE: 'c.open = c.open', base.NUMBER: 'c.open = c.open',
          OWNER: 'c.mode = Mode.Off', INNER: RENAME, ASK: RENAME, '': RENAME}
WEAK = ('number', 'bare')       # nothing they own
NO_VAL = ('number', 'bare', 'owner', 'inner', 'itself', 'itselfrecv')

# name -> (array type, where the loop is, what the round does)
FIXED, SOME = '[H; 2]', '[H; <= 4]'
MOVES = {
    'rotate': ('list', FIXED, 'gs[0].xs', 'gs.push(gs.remove(0))'),
    'rotatesome': ('list', SOME, 'gs[0].xs', 'gs.push(gs.remove(0))'),
    'columns': ('column', FIXED, 'gs[0].xs', 'gs.push(gs.remove(0))'),
    'front': ('list', FIXED, 'gs[0].xs', 'gs.push(gs.remove(0))\n    gs.insert(0, gs.pop())'),
    'otherlist': ('list', FIXED, 'gs[0].xs', 'hs.push(gs.remove(0))'),
    'local': ('list', FIXED, 'gs[0].xs', 'var t = gs.remove(0)\n    t.pad = 5\n    hs.push(t.take())'),
    'passed': ('list', FIXED, 'gs[0].xs', 'hs.push(give())'),
    'shared': ('list', FIXED, 'gs[0].xs', 'sh.h = gs.remove(0)'),
    'optional': ('list', FIXED, 'gs[0].xs', 'hold = gs.remove(0)'),
    'taken': ('list', FIXED, 'gs[0].xs', 'hold = gs.remove(0)\n    val t = hold.take()\n    if t != null { hs.push(t.take()) }'),
    'optelem': ('opt', '[H?; 2]', 'os', 'val t = os[0].take()\n    if t != null { ws.push(t.take()) }'),
    'optlist': ('opt', '[H?]', 'ol', 'val t = ol[0].take()\n    if t != null { ws.push(t.take()) }'),
    'optview': ('opt', '[H?]', 'ol.view()', 'val t = ol[0].take()\n    if t != null { ws.push(t.take()) }'),
    'nestedview': ('shelf', FIXED, 'o.xs.view()', 'ss.push(ss.remove(0))'),
    'nestedearly': ('shelf', FIXED, 'o.xs.view()', 'ss.push(ss.remove(0))'),
    'element': ('list', SOME, 'gs[0].xs', 'gs[1].xs.push(gs[0].xs.remove(0))'),
    'self': ('list', SOME, 'gs[0].xs', 'gs[0].xs.push(gs[0].xs.remove(0))'),
    'elementlist': ('list', SOME, 'gs[0].xs', 'ws.push(gs[0].xs.remove(0))'),
    'field': ('list', SOME, 'gs[0].xs', 'one = gs[0].xs.remove(0)'),
    'nested': ('shelf', FIXED, 'o.xs', 'ss.push(ss.remove(0))'),
    'twice': ('list', FIXED, 'gs[0].xs', 'hs.push(gs.remove(0))\n    gs.push(hs.pop())'),
    'gone': ('list', FIXED, 'gs[0].xs', 'val t = gs.remove(0)'),
}
BETWEENS = ('none', 'changed', 'assigned')
TARGETS = ('own', 'other', 'far', 'none', 'release', 'spare')


def program(kind, move):
    conn, decl, ety, pty, lent, rd, change, truth = KINDS[kind]
    shape, aty, loop, act = MOVES[move]
    places = [('gs', 'xs'), ('hs', 'xs')]
    each = []       # (loop header lines, place)
    for lst, f in places:
        each.append((f'for i in range({lst}.len()) {{ for j in range({lst}[i].{f}.len()) {{', f'{lst}[i].{f}[j]', '} }'))
    each.append(('for i in range(ws.len()) {', 'ws[i]', '}'))
    each.append(('if true {', 'one', '}'))
    each.append(('for i in range(ss.len()) { for k in range(2) { for j in range(2) {', 'ss[i].boxes[k].xs[j]', '} } }'))
    each.append(('for j in range(sh.h.xs.len()) {', 'sh.h.xs[j]', '}'))

    def find(name, ret, body, other):
        out = f'func {name}(id: Int){ret} {{\n'
        for head, at, tail in each:
            out += f'    {head} if {at}.n == id {{ {body.format(at=at)} }} {tail}\n'
        # (a global optional is not narrowed: through a parameter)
        if ret:
            out += f'    val held = {name}_in(hold, id)\n    if held != "gone" {{ return held }}\n'
        else:
            out += f'    {name}_in(hold, id)\n'
        body = body.format(at='o.xs[j]')
        var = '' if ret else 'var '
        return f'''func {name}_at({var}o: Holder, id: Int){ret} {{
    for j in range(o.xs.len()) {{ if o.xs[j].n == id {{ {body} }} }}
{other}}}
func {name}_in({var}o: Holder?, id: Int){ret} {{
    if o != null {{ {'return ' if ret else ''}{name}_at(o, id) }}
{other}}}
{out}{other}}}
'''

    helpers = find('chg', '', change + '\n return', '')
    # (the kinds that name the object in their change)
    part = change[:-len('.shut()')] if change.endswith('.c.shut()') or not conn else ''
    helpers += f'func assign(var c: {'Conn' if conn else 'H'}) {{ {ASSIGN[conn]} }}\n'
    helpers += find('mend', '', (f'assign({part})' if part else change) + '\n return', '')
    helpers += find('truth', ' -> String', f'return {truth}', '    return "gone"\n')
    helpers += find('put', '', '{at} = H(70)\n return', '')
    inner = f'''if x.n == 1 {{
                {'' if move == 'nestedearly' else 'moves()'}
                if between == "changed" {{ chg(1) }}
                if between == "assigned" {{ mend(1) }}
                val was = truth(1)
                val got = {f'{lent}.ask(func() {{ act() }})' if kind.endswith('recv') else f'use({lent}, func() {{ act() }})'}
                if between == "none" and target != "release" and was != "gone" {{ println("R {{got}} T {{truth(1)}}") }}
                stop = true
            }}'''
    if shape == 'opt':
        inner = f'if x != null {{ {inner} }}'
    head, tail = (f'{loop}.forEach(func(x: {"H?" if shape == "opt" else "H"})', '})') if kind == 'each' else (f'for x in {loop}', '}')
    body = f'        {head} {{\n            {inner}\n        {tail}\n'
    if shape == 'shelf':
        early = '            if o.pad == 0 { moves() }\n' if move == 'nestedearly' else ''
        body = f'        for o in ss[0].boxes {{\n{early}{body}        }}\n'
    return f'''{conn}{decl}object Holder {{
    var pad: Int
    var xs: {'[H; 2]' if shape == 'opt' else aty}
    init(b: Int) {{
        self.pad = b
        self.xs = [H(b + 1), H(b + 2)]
    }}
}}
object Shelf {{
    var boxes: [Holder; 2]
    init(b: Int) {{ self.boxes = [Holder(b), Holder(b + 2)] }}
}}
var stop = false
var between = "none"
var target = "none"
var gs: [Holder{', layout: soa' if shape == 'column' else ''}] = [Holder({100 if shape in ('shelf', 'opt') else 0}), Holder(20)]
var hs: [Holder] = []
var ws: [H] = []
var one: H = H(40)
var hold: Holder? = null
var sh: shared Holder2 = shared Holder2(50)
var ss: [Shelf] = [Shelf({0 if shape == 'shelf' else 200}), Shelf(210)]
{'var ol: [H?] = [H(1), H(2)]' + chr(10) if move in ('optlist', 'optview') else ''}var os: [H?; 2] = [H({1 if move == 'optelem' else 301}), H({2 if move == 'optelem' else 302})]
object Holder2 {{
    var h: Holder
    init(b: Int) {{ self.h = Holder(b) }}
}}
func give() -> Holder {{ return gs.remove(0) }}
{helpers}func moves() {{
    {act}
}}
func act() {{
    if target == "own" {{ chg(1) }}
    if target == "other" {{ chg(2) }}
    if target == "far" {{ chg(22) }}
    if target == "release" {{ put(1) }}
    if target == "spare" {{ put(2) }}
}}
func use(p: {pty}, f: func() -> Void) -> String {{
    f()
    return {rd}
}}
func main(args: [String]) {{
    between = args[args.len() - 2]
    target = args[args.len() - 1]
    if true {{
{body}    }}
    println("end")
}}
'''


def expected(kind, move, between, target):
    """The outcomes that are right."""
    if kind == 'each':
        return ('removed', 'pin')       # nothing leaves an array under a stage (#2390)
    if move == 'gone':
        # Nobody keeps it; a list in it is still pinned by the round.
        return ('pin',) if kind == 'owner' else ('ok',)
    if target == 'own':
        return ('stop',)
    if target == 'release':
        # The assignment knows the type of what it replaces, so the object
        # is found also when it owns no memory, was changed since it left
        # or lies in a variable of its own (#3233).
        # But a call that was lent the loop's copy of it in its own type goes
        # on: the loop keeps what its copy owns (#3106).
        if kind in OWN_TYPE:
            return ('ok', 'stop', 'pin')
        return ('stop',)
    if target == 'far' and between != 'none' and kind in NO_VAL:
        # Nothing tells the changed object from one of another array.
        return ('ok', 'stop')
    if target in ('other', 'spare') and between != 'none' and kind in NO_VAL and move in ('nestedview', 'nestedearly'):
        # A round of a loop over a view knows its own element alone, not that
        # the other one is where it was (#3105).
        return ('ok', 'stop')
    if target in ('other', 'spare') and between != 'none' and kind in WEAK + ('inner',):
        # (`inner`: the object in it that is changed is a number)
        # It may have the value the other one left with.
        return ('ok', 'stop')
    if target == 'spare' and kind == 'owner':
        return ('ok', 'pin')    # (the round pins the list of each element)
    return ('ok',)


def run_one(ironc, work, kind, move, valgrind):
    """[(name, verdict, note)] of one program, for each between and target."""
    name = f'{kind}_{move}'
    src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(program(kind, move))
    b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600)
    if b.returncode != 0:
        return [(name, 'fail', 'does not build: ' + (b.stderr + b.stdout)[:600])]
    out = []
    for between, target in itertools.product(BETWEENS, TARGETS):
        if move in ('optelem', 'optlist', 'optview') and target in ('other', 'spare'):
            continue            # (it is not looked up in there)
        want = expected(kind, move, between, target)
        cell = f'{name}_{between}_{target}'
        cmd = [exe, between, target]
        if valgrind:
            cmd = ['valgrind', '-q', '--error-exitcode=97', '--leak-check=no'] + cmd
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300, cwd=work)
        if valgrind and (r.returncode == 97 or 'Invalid read' in r.stderr or 'uninitialised' in r.stderr):
            out.append((cell, 'fail', 'memory error: ' + r.stderr[:600]))
            continue
        got, note = base.classify(r.stdout, r.stderr, r.returncode)
        if got == 'stale' or got in want:
            out.append((cell, 'stale' if got == 'stale' else 'ok', note))
        elif want == ('stop',) and target == 'own' and got == 'ok':
            out.append((cell, 'stale', 'ran on'))
        else:
            out.append((cell, 'fail', f'expected {" or ".join(want)}, got {got} {note}'))
    os.remove(exe)
    return out


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs = int(args[args.index('-j') + 1]) if '-j' in args else 4
    stride = int(args[args.index('--stride') + 1]) if '--stride' in args else 1
    only = args[args.index('--only') + 1] if '--only' in args else ''
    valgrind, expect_stale = '--valgrind' in args, '--expect-stale' in args
    cases = [c for c in [c for c in itertools.product(KINDS, MOVES)
                          if c[0] != 'each' or c[1] in ('rotate', 'columns', 'self')][::stride] if only in '_'.join(c)]
    if '--list' in args:
        print('\n'.join('_'.join(c) for c in cases))
        return 0
    if valgrind and not shutil.which('valgrind'):
        print('for_round_lent_stored_again_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    cells = []
    with ThreadPoolExecutor(jobs) as ex:
        for got in ex.map(lambda c: run_one(ironc, work, c[0], c[1], valgrind), cases):
            cells += got
    failed = [c for c in cells if c[1] == 'fail']
    stale = [c for c in cells if c[1] == 'stale']
    for name, _, note in failed[:400]:
        print(f'FAIL {name}: {note}')
    if not expect_stale:
        for name, _, note in stale[:400]:
            print(f'STALE {name}: {note}')
    print(f'{len(cases)} programs, {len(cells)} runs, {len(stale)} show the object as it was, '
          f'{len(failed)} other failures')
    if not cells or ((failed or stale) and not expect_stale):
        print('for_round_lent_stored_again_matrix FAILED')
        return 1
    print('for_round_lent_stored_again_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
