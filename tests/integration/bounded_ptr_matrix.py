#!/usr/bin/env python3
"""A pointer to an element of a bounded vector that is kept and read after
the element left the vector (#2848) or its slot in it (#3160): every combination of where the vector
is, how the pointer is made, what is done to the vector before the pointer
is read and what the element owns.

A bounded vector keeps its elements inline, in storage that outlives them.
A pointer to an element, or to a place inside one, is good while that
storage lives and the element has kept its slot. The vector
starts with three elements and the pointer is made to the second. The
program must stop with `stale pointer dereference` where the pointer is
read if and only if, in between, the vector was left with fewer than two
elements or the second element moved to another slot, and must print what this script computes otherwise: the pointer
reads the value that is in the second slot when it reads.

  place   global    a global vector
          field     a field of a global object
          local     a field of a local object of `main`
          heap      a field of an object behind a `heap` handle
          nested    a field of an element of another bounded vector
          narrowed  a field of the value of a local optional `var` that is
                    tested for null and assigned again later. A pointer
                    made for a call into such a place is lent for that
                    call (manual 6.4): `ret`, `method`, `varret` and
                    `kept` stop at the read whatever the change. One
                    bound to a `val` is held to the rule above
  use     bind      `val q: *Part = v[1]`
          part      `val q: *Leg = v[1].leg`, a place inside the element
          ret       the result of a function given `v[1]` as a `*Part`
          method    the result of a method of the element that returns a
                    pointer to a field of `self`
          varret    the result of a function given `v[1]` as a `var`
                    parameter that returns a pointer to a field of it
          kept      a pointer a function was given, kept in a field of a
                    global object and read out of it
          inner     a pointer to an element of a bounded vector kept in
                    the element (`v[1].legs[0]`)
  change  pop2      pop() twice                                      stops
          clear     clear()                                          stops
          remove2   remove(0) twice                                  stops
          poppush   pop() twice, then push: the slot holds an
                    element again, the one the pointer was made to
                    left                                             stops
          empty     the vector is assigned []                        stops
          short     the vector is assigned one element               stops
          whole     what the vector lies in is replaced by a value
                    whose vector has one element                     stops
          outer     the outer vector is popped (place nested)        stops
          free      the object is freed (place heap)                 stops
          removeit  remove(1): the third element takes the slot      stops
          before    remove(0): the same                              stops
          insert    insert(0, v): the first element takes the slot   stops
          insertat  insert(1, v): the new element takes the slot     stops
          revfour   push, then reverse(): the third takes the slot   stops
          pop1      pop() once                                       runs
          removeaft remove(2): an element after it                   runs
          insertaft insert(2, v): the same                           runs
          reverse   reverse(): the second of three stays             runs
          long      the vector is assigned two elements              runs
          wholelong what the vector lies in is replaced by a value
                    whose vector has two elements                    runs
          value     the element is assigned another value            runs
          push      push                                             runs
          other     another vector of the same type is cleared       runs
          none      nothing                                          runs
  kind    plain     the element holds numbers
          owning    the element owns a String, a list and a handle

For `inner` the pointer is to the first element of the vector `legs` of
the second element, which has two: it also stops when the element it lies
in is replaced by one whose `legs` is empty (`value`).

Each program is checked (it must pass `check` in every mode, or be
rejected by the borrow checker where it runs), built and run under
valgrind: a stop must be the panic after the line "before", with no memory
error; a run must print the computed number, with no memory error and no
leak.

Usage: bounded_ptr_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--expect-broken] [--release]
--expect-broken: for a compiler without the fix; counts the programs built
to stop that do not stop and fails if none is found.

Three more programs keep the pointer in a function of an Iron library,
built once and used through its stub: called directly and through a
function of the program, with the element leaving and staying. One
program holds the elements that `sort` can move and arrays of fixed size, whose
elements a `reverse()` and a `sort` move (ORDER_CELLS).
One program, in two builds, holds the line a panic names inside an assignment
that is followed by the look at the vector it replaced.
"""
import argparse
import itertools
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

MESSAGE = 'stale pointer dereference'
INDEX_MESSAGE = 'index out of bounds'
PLACES = ('global', 'field', 'local', 'heap', 'nested', 'narrowed')
USES = ('bind', 'part', 'ret', 'method', 'varret', 'kept', 'inner')
STOPS = ('pop2', 'clear', 'remove2', 'poppush', 'empty', 'short', 'whole', 'outer', 'free',
         'removeit', 'before', 'insert', 'insertat', 'revfour')
RUNS = ('pop1', 'removeaft', 'insertaft', 'reverse', 'long', 'wholelong', 'value', 'push',
        'other', 'none')
CHANGES = STOPS + RUNS
KINDS = ('plain', 'owning')
TEXT = 'name number long enough for the heap: '
# The number of the element in the second slot once the change is made.
SLOT = {'pop1': 4, 'removeaft': 4, 'insertaft': 4, 'reverse': 4, 'long': 8, 'wholelong': 8,
        'value': 10, 'push': 4, 'other': 4, 'none': 4}
# The elements whose vector `legs` has two elements; the others have none.
WITH_LEGS = (4, 8)


def program(place, use, change, kind):
    """The source, and what it prints after "before" (None: it stops).
    None for a combination that cannot be written."""
    if change in ('whole', 'wholelong') and place == 'global':
        return None                     # the vector lies in nothing
    if change == 'outer' and place != 'nested':
        return None
    if change == 'free' and place != 'heap':
        return None
    own = kind == 'owning'
    out = []
    w = out.append
    w(f'-- generated by bounded_ptr_matrix.py: {place} {use} {change} {kind}')
    w('object Hub { var n: Int  init(n: Int) { self.n = n } }')
    w('object Leg {')
    w('    var q: Int')
    if own:
        w('    var tag: String')
    w('    init(q: Int) {')
    w('        self.q = q')
    if own:
        w(f'        self.tag = "{TEXT}{{q}}"')
    w('    }')
    w('}')
    w('object Part {')
    w('    var n: Int')
    w('    var leg: Leg')
    w('    var legs: [Leg; <=2]')
    if own:
        w('    var nm: String')
        w('    var hub: shared Hub')
        w('    var xs: [Int]')
    w('    init(n: Int) {')
    w('        self.n = n')
    w('        self.leg = Leg(n)')
    w('        self.legs = []')
    w(f'        if n == {WITH_LEGS[0]} or n == {WITH_LEGS[1]} {{')
    w('            self.legs.push(Leg(n))')
    w('            self.legs.push(Leg(n + 1))')
    w('        }')
    if own:
        w(f'        self.nm = "{TEXT}{{n}}"')
        w('        self.hub = shared Hub(n)')
        w('        self.xs = [n, n]')
    w('    }')
    w('    func me() -> *Leg {')
    w('        self.n += 0')
    w('        return self.leg')
    w('    }')
    w('}')
    w('object Keep { var p: ?*Part  init() { self.p = null } }')
    w('var keep: Keep = Keep()')
    w('func pick(p: *Part) -> *Part { return p }')
    w('func leg_of(var p: Part) -> *Leg { return p.leg }')
    w('func stash(p: *Part) { keep.p = p }')
    reads = 'p.n + p.leg.q' + (' + p.nm.len() + p.hub.n + p.xs.sum()' if own else '')
    w(f'func read(p: *Part) -> Int {{ return {reads} }}')
    w('func read_leg(p: *Leg) -> Int { return p.q' + (' + p.tag.len()' if own else '') + ' }')
    w('func read_kept() -> Int {')
    w('    val p = keep.p')
    w('    if p != null { return read(p) }')
    w('    return -1')
    w('}')

    def fresh():
        return {'poppush': 'val fresh = Part(6)',
                'empty': 'val fresh: [Part; <=4] = []',
                'short': 'val fresh: [Part; <=4] = [Part(7)]',
                'insert': 'val fresh = Part(9)',
                'insertat': 'val fresh = Part(9)',
                'insertaft': 'val fresh = Part(9)',
                'revfour': 'val fresh = Part(6)',
                'long': 'val fresh: [Part; <=4] = [Part(7), Part(8)]',
                'value': 'val fresh = Part(10)',
                'push': 'val fresh = Part(6)'}.get(change)

    def steps(v, other):
        return {'pop2': [f'{v}.pop()', f'{v}.pop()'],
                'clear': [f'{v}.clear()'],
                'remove2': [f'{v}.remove(0)', f'{v}.remove(0)'],
                'poppush': [f'{v}.pop()', f'{v}.pop()', f'{v}.push(fresh.copy())'],
                'empty': [f'{v} = fresh'],
                'short': [f'{v} = fresh'],
                'pop1': [f'{v}.pop()'],
                'removeit': [f'{v}.remove(1)'],
                'before': [f'{v}.remove(0)'],
                'removeaft': [f'{v}.remove(2)'],
                'insert': [f'{v}.insert(0, fresh.copy())'],
                'insertat': [f'{v}.insert(1, fresh.copy())'],
                'insertaft': [f'{v}.insert(2, fresh.copy())'],
                'revfour': [f'{v}.push(fresh.copy())', f'{v}.reverse()'],
                'reverse': [f'{v}.reverse()'],
                'long': [f'{v} = fresh'],
                'value': [f'{v}[1] = fresh.copy()'],
                'push': [f'{v}.push(fresh.copy())'],
                'other': [f'{other}.clear()'],
                'none': []}.get(change)

    three = '[Part(3), Part(4), Part(5)]'
    w('object Desk {')
    w('    var w: [Part; <=4]')
    w('    var v: [Part; <=4]')
    w('    init(k: Int) {')
    w(f'        self.w = {three}')
    w('        if k == 0 { self.v = [Part(7)] } else {')
    w(f'            if k == 2 {{ self.v = [Part(7), Part(8)] }} else {{ self.v = {three} }}')
    w('        }')
    w('    }')
    w('}')
    k = 0 if change == 'whole' else 2
    replaced = change in ('whole', 'wholelong')
    body = []
    if place == 'global':
        w(f'var gv: [Part; <=4] = {three}')
        w(f'var gw: [Part; <=4] = {three}')
        v, other, whole = 'gv', 'gw', None
    elif place == 'field':
        w('var gd: Desk = Desk(1)')
        v, other, whole = 'gd.v', 'gd.w', 'gd'
    elif place == 'local':
        body.append('var d = Desk(1)')
        v, other, whole = 'd.v', 'd.w', 'd'
    elif place == 'heap':
        body.append('var h = heap Desk(1)')
        v, other, whole = 'h.v', 'h.w', None
        if replaced:
            return None
    elif place == 'narrowed':
        body.append('var lo: Desk? = Desk(1)')
        v, other, whole = 'lo.v', 'lo.w', 'lo'
    else:
        w('var gs: [Desk; <=3] = [Desk(1), Desk(1)]')
        v, other, whole = 'gs[1].v', 'gs[1].w', 'gs[1]'
    if change == 'outer':
        changes = ['gs.pop()']
    elif change == 'free':
        changes = ['free h']
    elif replaced:
        changes = [f'{whole} = Desk({k})']
    else:
        changes = ([fresh()] if fresh() else []) + steps(v, other)
    inline = place in ('local', 'heap', 'narrowed')
    if not inline:
        w('func change() {')
        for s in changes:
            w(f'    {s}')
        w('}')
    e = f'{v}[1]'
    make = {'bind': f'val q: *Part = {e}',
            'part': f'val q: *Leg = {e}.leg',
            'ret': f'val q = pick({e})',
            'method': f'val q = {e}.me()',
            'varret': f'val q = leg_of({e})',
            'kept': f'stash({e})',
            'inner': f'val q: *Leg = {e}.legs[0]'}[use]
    read = {'bind': 'read(q)', 'ret': 'read(q)', 'kept': 'read_kept()'}.get(use, 'read_leg(q)')
    w('func main() {')
    for s in body:
        w(f'    {s}')
    pad = '    '
    if place == 'narrowed':
        w('    if lo != null {')
        pad = '        '
    w(f'{pad}{make}')
    w(f'{pad}println("before")')
    if inline:
        for s in changes:
            w(f'{pad}{s}')
    else:
        w(f'{pad}change()')
    w(f'{pad}println("{{{read}}}")')
    w(f'{pad}println("done")')
    if place == 'narrowed':
        w('    }')
        w('    lo = null')
    if place == 'heap':
        w('    free h')
    w('}')

    src = '\n'.join(out) + '\n'
    if change in STOPS:
        return src, None
    if place == 'narrowed' and use in ('ret', 'method', 'varret', 'kept'):
        # the address of a place in the value of such a variable is lent to
        # the call it is made for (manual 6.4): what the call returns or
        # keeps is stale once it has returned, whatever the vector does
        return src, None
    n = SLOT[change]
    if use == 'inner' and n not in WITH_LEGS:
        return src, None
    text = len(TEXT) + len(str(n))
    if use in ('bind', 'ret', 'kept'):
        want = n + n + ((text + n + 2 * n) if own else 0)
    else:
        want = n + (text if own else 0)
    return src, f'{want}\ndone\n'


def run_one(args):
    ironc, work, name, src, want, valgrind, release = args
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as fh:
        fh.write(src)
    exe = os.path.join(work, name + '.bin')
    for mode in (('--borrow-check=off',), ('--borrow-check=on',), ('--borrow-check=strict',)):
        chk = subprocess.run([ironc, 'check', *mode, path], capture_output=True, text=True, timeout=120)
        if chk.returncode != 0:
            # where the checker runs it may see the pointer go stale
            text = chk.stdout + chk.stderr
            if '--borrow-check=off' not in mode and 'error[E03' in text and 'error[E02' not in text and 'error[E00' not in text:
                continue
            return name, 'check', f'{" ".join(mode) or "default"}: {text[:600]}'
    flags = ['--release'] if release else []
    bld = subprocess.run([ironc, 'build', '--borrow-check=off', path, *flags, '-o', exe], capture_output=True, text=True,
                         timeout=300, cwd=work)
    if bld.returncode != 0:
        return name, 'build', (bld.stdout + bld.stderr)[:600]
    cmd = [exe]
    if valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
               '--errors-for-leak-kinds=definite,indirect'] if want is not None else \
              ['valgrind', '-q', '--error-exitcode=77']
        cmd.append(exe)
    run = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
    memory = valgrind and any(line.startswith('==') for line in run.stderr.splitlines())
    if want is None:
        # The read of a pointer to an element of `legs` stops at the
        # check of its index when the element now in the slot has an empty
        # `legs` and the pointer is made again where it is read.
        stopped = MESSAGE in run.stderr or (('_poppush_' not in name or '_inner_' in name) and INDEX_MESSAGE in run.stderr)
        if run.returncode in (134, -6) and stopped and run.stdout == 'before\n' and not memory:
            return name, 'ok', ''
        return name, 'not stopped', f'exit {run.returncode}: {run.stdout[-200:]!r} {run.stderr[:400]!r}'
    if run.returncode == 0 and run.stdout == 'before\n' + want and not memory:
        return name, 'ok', ''
    return name, 'wrong run', f'exit {run.returncode}: {run.stdout[-200:]!r}, wanted {want!r} {run.stderr[:400]!r}'


LIBRARY = """pub object El {
    pub var n: Int
    pub var name: String
    pub init(k: Int) {
        self.n = k
        self.name = "a name long enough to live on the heap, number {k}"
    }
}
var kept: ?*El = null
pub func lib_stash(var e: El) {
    e.n += 0
    kept = e
}
pub func lib_show() {
    val q = kept
    if q != null {
        println("{q.n}: {q.name}")
    }
}
"""

LIBRARY_APP = """var gv: [El; <=4] = [El(1), El(2), El(3)]
func note(var e: El) {
    lib_stash(e)
}
func main() {
    %s
    println("before")
    %s
    lib_show()
}
"""

LIBRARY_CELLS = {
    # the pointer is kept by a function of an Iron library, which has no
    # body in the program: called directly and through a function of the
    # program, which must count as one that keeps
    'library_direct_pop2': ('lib_stash(gv[1])', 'gv.pop()\n    gv.pop()', None),
    'library_wrapper_pop2': ('note(gv[1])', 'gv.pop()\n    gv.pop()', None),
    'library_wrapper_pop1': ('note(gv[1])', 'gv.pop()',
                             '2: a name long enough to live on the heap, number 2\n'),
}


def library_cells(ironc, work, only, valgrind):
    """Build the library once and each program against its stub, the way
    borrow_stub.sh does."""
    cells = {n: c for n, c in LIBRARY_CELLS.items() if only in n}
    iron = os.path.join(os.path.dirname(ironc), 'iron')
    if not cells or not os.path.exists(iron):
        return [], 0, 0
    lib = os.path.join(work, 'library', 'lib')
    os.makedirs(os.path.join(lib, 'src'), exist_ok=True)
    with open(os.path.join(lib, 'iron.toml'), 'w') as fh:
        fh.write('[package]\nname = "keeper"\nversion = "0.1.0"\ntype = "lib"\n')
    with open(os.path.join(lib, 'src', 'lib.iron'), 'w') as fh:
        fh.write(LIBRARY)
    env = dict(os.environ, PATH=os.path.dirname(ironc) + os.pathsep + os.environ.get('PATH', ''))
    bld = subprocess.run([iron, 'build', '--borrow-check=off'], capture_output=True, text=True, timeout=300, cwd=lib, env=env)
    stub = os.path.join(lib, 'target', 'keeper.iron-stub')
    if bld.returncode != 0 or not os.path.exists(stub):
        return [('library', 'build', (bld.stdout + bld.stderr)[:600])], 0, 0
    with open(stub) as fh:
        stub_text = fh.read()
    out, stops, runs = [], 0, 0
    for name, (call, change, want) in cells.items():
        stops += want is None
        runs += want is not None
        packed = os.path.join(lib, 'target', name + '.package.iron')
        with open(packed, 'w') as fh:
            fh.write(f'-- @file: "keeper.iron-stub" @line: 1 @lines: {len(stub_text.splitlines())}\n')
            fh.write(stub_text)
            fh.write(f'-- @file: "{name}.iron" @line: 1\n')
            fh.write(LIBRARY_APP % (call, change))
        exe = os.path.join(lib, 'target', name + '.bin')
        bld = subprocess.run([ironc, 'build', '--borrow-check=off', '--packed-source', packed, '-L.', '-lkeeper', '-o', exe],
                             capture_output=True, text=True, timeout=300, cwd=os.path.join(lib, 'target'), env=env)
        if bld.returncode != 0:
            out.append((name, 'build', (bld.stdout + bld.stderr)[:600]))
            continue
        cmd = (['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [exe]
        run = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        memory = valgrind and any(line.startswith('==') for line in run.stderr.splitlines())
        if want is None:
            good = run.returncode in (134, -6) and MESSAGE in run.stderr and run.stdout == 'before\n' and not memory
            out.append((name, 'ok' if good else 'not stopped',
                        f'exit {run.returncode}: {run.stdout[-200:]!r} {run.stderr[:400]!r}'))
        else:
            good = run.returncode == 0 and run.stdout == 'before\n' + want and not memory
            out.append((name, 'ok' if good else 'wrong run',
                        f'exit {run.returncode}: {run.stdout[-200:]!r}, wanted {want!r} {run.stderr[:400]!r}'))
    return out, stops, runs


# A pointer to one element of a vector or an array that is reordered: the
# type, the value, the index of the pointer, the change, what the read
# prints (None: it stops).
NUMBERS, WORDS, ROWS = '[3, 1, 2]', '["c", "a", "b"]', '[Row(3), Row(1), Row(2)]'
ORDER_TYPES = {'numbers': ('Int', NUMBERS), 'words': ('String', WORDS), 'rows': ('Row', ROWS)}
ORDER_CELLS = [
    (f'order_{size}_{elem}_{change}_{at}', elem, bound, change, at)
    for size, bound in (('bounded', '<=4'), ('fixed', '3'))
    for elem in ORDER_TYPES
    for change in ('sort', 'reverse', 'other', 'value')
    for at in (0, 1, 2)
    if (change != 'sort' or elem != 'rows') and (change != 'value' or at == 1)
]


def order_program():
    """Every cell in one program: CELL in the environment says which."""
    out = ['import os\nobject Row { var n: Int  init(n: Int) { self.n = n } }\n']
    main_ = ['func main() {\n    val cell = OS.env_or("CELL", "")\n    println("before")\n']
    for name, elem, bound, change, at in ORDER_CELLS:
        t, made = ORDER_TYPES[elem]
        act = {'sort': 'xs.sort()', 'reverse': 'xs.reverse()', 'other': 'ys.reverse()',
               'value': 'xs[%d] = %s' % (at, {'numbers': '9', 'words': '"z"', 'rows': 'Row(9)'}[elem])}[change]
        out.append(f'func {name}() {{\n    var xs: [{t}; {bound}] = {made}\n    var ys: [{t}; {bound}] = {made}\n'
                   f'    val q: *{t} = xs[{at}]\n    {act}\n'
                   f'    println("{{q{".n" if elem == "rows" else ""}}} {{ys.len()}}")\n}}\n')
        main_.append(f'    if cell == "{name}" {{ {name}() }}\n')
    return ''.join(out + main_) + '}\n'


def order_cells(ironc, work, only, valgrind, flags):
    cells = [c for c in ORDER_CELLS if only in c[0]]
    if not cells:
        return [], 0, 0
    path = os.path.join(work, 'order.iron')
    exe = os.path.join(work, 'order.bin')
    with open(path, 'w') as fh:
        fh.write(order_program())
    bld = subprocess.run([ironc, 'build', path, *flags, '-o', exe], capture_output=True, text=True,
                         timeout=300, cwd=work)
    if bld.returncode != 0:
        return [('order', 'build', (bld.stdout + bld.stderr)[:600])], 0, 0
    out, stops = [], 0
    for name, elem, bound, change, at in cells:
        moved = change == 'sort' or (change == 'reverse' and at != 1)
        stops += moved
        run = subprocess.run((['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [exe],
                             capture_output=True, text=True, timeout=120, env=dict(os.environ, CELL=name))
        memory = valgrind and any(line.startswith('==') for line in run.stderr.splitlines())
        if moved:
            good = run.returncode in (134, -6) and MESSAGE in run.stderr and run.stdout == 'before\n'
        else:
            first = {'numbers': '312', 'words': 'cab', 'rows': '312'}[elem][at]
            if change == 'value':
                first = {'numbers': '9', 'words': 'z', 'rows': '9'}[elem]
            good = run.returncode == 0 and run.stdout == f'before\n{first} 3\n'
        out.append((name, 'ok' if good and not memory else 'not stopped' if moved else 'wrong run',
                    f'exit {run.returncode}: {run.stdout[-200:]!r} {run.stderr[:400]!r}'))
    return out, stops, len(cells) - stops


SITE = """object Row {
    val cells: [Int; <=4]
}

func pick(n: Int) -> Int {
    return n + 4
}

func main() {
    var rows: [Row; <=4] = [Row([1, 2])]
    var row = rows[0]
    val i = pick(1)
    println("before")
    row = rows[i]
    println("{row.cells.len()}")
}
"""


def site_cell(ironc, work, only):
    """The assignment of a value that keeps a bounded vector is followed by
    a look at the pointers into the vector it replaced, and is written
    aside for that: the check of an index inside it must still name the
    line of the assignment (14), not the line of the statement before."""
    out = []
    for name, flags in (('site_default', []), ('site_release', ['--release'])):
        if only not in name:
            continue
        d = os.path.join(work, name)
        os.makedirs(d, exist_ok=True)
        path = os.path.join(d, name + '.iron')
        with open(path, 'w') as fh:
            fh.write(SITE)
        exe = os.path.join(d, name + '.bin')
        bld = subprocess.run([ironc, 'build', '--borrow-check=off', path, *flags, '-o', exe], capture_output=True, text=True,
                             timeout=300, cwd=d)
        if bld.returncode != 0:
            out.append((name, 'build', (bld.stdout + bld.stderr)[:600]))
            continue
        run = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        good = run.returncode in (134, -6) and run.stdout == 'before\n' and f'{name}.iron:14\n' in run.stderr
        out.append((name, 'ok' if good else 'wrong site', f'exit {run.returncode}: {run.stderr[:400]!r}'))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    ap.add_argument('--release', action='store_true')
    a = ap.parse_args()
    valgrind = not a.no_valgrind and shutil.which('valgrind') is not None
    if not a.no_valgrind and not valgrind:
        print('bounded_ptr_matrix SKIPPED (no valgrind)')
        return 0
    work = a.keep or tempfile.mkdtemp(prefix='bounded_ptr_matrix_')
    os.makedirs(work, exist_ok=True)
    jobs = []
    stops = runs = 0
    for place in PLACES:
        for use in USES:
            for change in CHANGES:
                for kind in KINDS:
                    made = program(place, use, change, kind)
                    name = f'{place}_{use}_{change}_{kind}'
                    if made is None or a.only not in name:
                        continue
                    src, want = made
                    stops += want is None
                    runs += want is not None
                    d = os.path.join(work, name)
                    os.makedirs(d, exist_ok=True)
                    jobs.append((os.path.abspath(a.ironc), d, name, src, want, valgrind, a.release))
    failed = []
    broken = 0
    lib_results, lib_stops, lib_runs = library_cells(os.path.abspath(a.ironc), work, a.only, valgrind)
    order_results, order_stops, order_runs = order_cells(os.path.abspath(a.ironc), work, a.only, valgrind,
                                                         ['--release'] if a.release else [])
    lib_results += order_results
    stops += lib_stops + order_stops
    runs += lib_runs + order_runs
    lib_results += site_cell(os.path.abspath(a.ironc), work, a.only)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        for name, status, detail in itertools.chain(lib_results, pool.map(run_one, jobs)):
            if status == 'ok':
                continue
            if a.expect_broken and status == 'not stopped':
                broken += 1
                continue
            failed.append((name, status, detail))
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, status, detail in failed:
        print(f'FAIL {name}: {status}: {detail}')
    if a.expect_broken:
        print(f'bounded_ptr_matrix: {broken} of {stops} programs built to stop do not stop, '
              f'{len(failed)} other failures')
        return 0 if broken > 0 and not failed else 1
    if failed:
        print(f'bounded_ptr_matrix FAILED: {len(failed)} of {stops + runs} programs')
        return 1
    if not a.only and (stops < 700 or runs < 750):
        print(f'bounded_ptr_matrix FAILED: only {stops} stops and {runs} runs generated')
        return 1
    print(f'bounded_ptr_matrix OK ({stops} stop, {runs} run as computed)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
