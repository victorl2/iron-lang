#!/usr/bin/env python3
"""An element that leaves its bounded vector, or moves in it, under a call
that uses it where it is (#2483, #3000, #3160): every combination of where the vector is, how the
call is given the element, what is done to the vector while the call is on its way
and what the element owns.

A method that changes its receiver, a `var` parameter and a pointer
parameter are given the address of the element, which lies in the vector.
The vector starts with three elements and the call is given the second.
The program must stop if and only if, while the call still runs or its
later arguments do, an operation takes the second element out, gives its
slot to another one (`remove(0)`, `insert(0, v)`, `reverse()` of four), or leaves the vector with
fewer than two elements (iron_runtime.h, iron_bvec_pin), and must print what
this script computes otherwise: the call reads the value that is in the
second slot when it reads.

  place   global    a global vector
          field     a field of a global object
          selffield a field of `self`; the object is a global
          elem      a field of an object that is an element of a list
          viewed    the same, named through a view of the list (#3000)
          nested    a field of an element of another bounded vector
          optional  a field of the value of an optional field of `self`
  use     recv      the receiver of a method that changes it
          vararg    an argument of a `var` parameter
          part      a field of the element as the receiver
          ptr       an argument of a `*T` parameter
          optptr    an argument of a `?*T` parameter
          later     an argument of a `*T` parameter; a later argument of
                    the same call makes the change
          recvlater the receiver; an argument of the call makes the change
  change  pop2      pop() twice                                      stops
          clear     clear()                                          stops
          remove2   remove(0) twice                                  stops
          poppush   pop() twice, then push                           stops
          empty     the vector is assigned []                        stops
          short     the vector is assigned one element               stops
          whole     what the vector lies in is replaced by a value
                    whose vector has one element                     stops
          outer     the outer vector is popped (place nested)        stops
          null      the optional is set to null (place optional)     stops,
                    with the panic of an optional left null (#2336; a
                    pointer argument pins the element alone)
          removeit  remove(1): the third element takes the slot      stops
          before    remove(0): the same                              stops
          insert    insert(0, v): the first element takes the slot   stops
          insertat  insert(1, v): the new element takes the slot     stops
          revfour   push, then reverse(): the third takes the slot   stops
          outerbefore  an element before it leaves the outer vector
                    (place nested)                                   stops
          outerinsert  one is inserted before it there (the same)    stops
          pop1      pop() once                                       runs
          removeaft remove(2): an element after it                   runs
          insertaft insert(2, v): the same                           runs
          reverse   reverse(): the second of three stays             runs
          long      the vector is assigned two elements              runs
          wholelong what the vector lies in is replaced by a value
                    whose vector has two elements                    runs
          value     the element is assigned another value            runs
          valueset  the same with set(1, v) (#2373)                  runs
          push      push                                             runs
          other     another vector of the same type is cleared       runs
          none      nothing                                          runs
          after     the vector is cleared after the call             runs
  kind    plain     the element holds numbers
          owning    the element owns a String, a list and a handle

Each program is checked (it must pass `check`), built and run under
valgrind: a stop must be the panic after the line "before", with no memory
error; a run must print the computed number, with no memory error and no
leak.

Usage: bounded_pin_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--no-valgrind] [--expect-broken] [--release]
--expect-broken: for a compiler without the fix; counts the programs built
to stop that do not stop and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

MESSAGE = 'an element left its bounded vector while a call that uses it is running'
NULL_MESSAGE = 'a value was set to null while a call that changes it is running'
MOVED_MESSAGE = 'an element moved in its bounded vector while a call that uses it is running'
PLACES = ('global', 'field', 'selffield', 'elem', 'viewed', 'nested', 'optional')
USES = ('recv', 'vararg', 'part', 'ptr', 'optptr', 'later', 'recvlater')
STOPS = ('pop2', 'clear', 'remove2', 'poppush', 'empty', 'short', 'whole', 'outer', 'null',
         'removeit', 'before', 'insert', 'insertat', 'revfour', 'outerbefore', 'outerinsert')
# The stops where the element is still in its vector, in another slot.
MOVED = ('remove2', 'before', 'insert', 'insertat', 'revfour', 'outerbefore', 'outerinsert')
RUNS = ('pop1', 'removeaft', 'insertaft', 'reverse', 'long', 'wholelong', 'value', 'valueset',
        'push', 'other', 'none', 'after')
CHANGES = STOPS + RUNS
KINDS = ('plain', 'owning')
TEXT = 'name number long enough for the heap: '
# The number of the element in the second slot once the change is made.
SLOT = {'pop1': 4, 'removeaft': 4, 'insertaft': 4, 'reverse': 4, 'long': 8, 'wholelong': 8,
        'value': 10, 'valueset': 10, 'push': 4, 'other': 4, 'none': 4, 'after': 4}


def program(place, use, change, kind):
    """The source, and what it prints after "before" or the panic it stops
    with. None for a combination that cannot be written."""
    if change in ('whole', 'wholelong') and place == 'global':
        return None                     # the vector lies in nothing
    if change in ('outer', 'outerbefore', 'outerinsert') and place != 'nested':
        return None
    if change == 'null' and place != 'optional':
        return None
    if place == 'optional' and use in ('later', 'recvlater'):
        return None                     # E0377 in every build: the later operand may replace the field
    if place == 'viewed' and use not in ('ptr', 'optptr', 'later'):
        return None                     # a method that changes it, a `var`: not through a readonly view
    own = kind == 'owning'
    later = use in ('later', 'recvlater')
    out = []
    w = out.append
    w(f'-- generated by bounded_pin_matrix.py: {place} {use} {change} {kind}')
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
    w('    func fill() -> Int {')
    w('        change()')
    w('        self.q += 1')
    w('        return self.q' + (' + self.tag.len()' if own else ''))
    w('    }')
    w('}')
    w('object Part {')
    w('    var n: Int')
    w('    var leg: Leg')
    if own:
        w('    var nm: String')
        w('    var hub: shared Hub')
        w('    var xs: [Int]')
    w('    init(n: Int) {')
    w('        self.n = n')
    w('        self.leg = Leg(n)')
    if own:
        w(f'        self.nm = "{TEXT}{{n}}"')
        w('        self.hub = shared Hub(n)')
        w('        self.xs = [n, n]')
    w('    }')
    reads = 'self.n + self.leg.q' + (' + self.nm.len() + self.hub.n + self.xs.sum()' if own else '')
    w('    func go() -> Int {')
    w('        change()')
    w('        self.n += 1')
    w(f'        return {reads}')
    w('    }')
    w('    func go_with(c: Int) -> Int {')
    w('        self.n += 1')
    w(f'        return {reads}')
    w('    }')
    w('}')
    preads = reads.replace('self.', 'p.')
    w('func bump(var p: Part) -> Int {')
    w('    change()')
    w('    p.n += 1')
    w(f'    return {preads}')
    w('}')
    w('func peek(p: *Part) -> Int {')
    w('    change()')
    w(f'    return {preads}')
    w('}')
    w('func peek_opt(p: ?*Part) -> Int {')
    w('    if p != null {')
    w('        change()')
    w(f'        return {preads}')
    w('    }')
    w('    return -1')
    w('}')
    w('func peek_with(p: *Part, c: Int) -> Int {')
    w(f'    return {preads}')
    w('}')
    w('func changed() -> Int {')
    w('    change()')
    w('    return 1')
    w('}')

    def call(path):
        e = f'{path}[1]'
        return {'recv': f'{e}.go()', 'vararg': f'bump({e})', 'part': f'{e}.leg.fill()',
                'ptr': f'peek({e})', 'optptr': f'peek_opt({e})',
                'later': f'peek_with({e}, changed())', 'recvlater': f'{e}.go_with(changed())'}[use]

    def fresh():
        """What the change makes before it touches the vector (a value made
        in the statement that writes it would be a later operand of the
        write, which the test of an optional field does not hold up to)."""
        return {'poppush': 'val fresh = Part(6)',
                'empty': 'val fresh: [Part; <=4] = []',
                'short': 'val fresh: [Part; <=4] = [Part(7)]',
                'insert': 'val fresh = Part(9)',
                'insertat': 'val fresh = Part(9)',
                'insertaft': 'val fresh = Part(9)',
                'long': 'val fresh: [Part; <=4] = [Part(7), Part(8)]',
                'value': 'val fresh = Part(10)',
                'valueset': 'val fresh = Part(10)',
                'revfour': 'val fresh = Part(6)',
                'push': 'val fresh = Part(6)'}.get(change)

    def steps(v, other):
        """What the change does to the vector named `v`."""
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
                'reverse': [f'{v}.reverse()'],
                'revfour': [f'{v}.push(fresh.copy())', f'{v}.reverse()'],
                'long': [f'{v} = fresh'],
                'value': [f'{v}[1] = fresh.copy()'],
                'valueset': [f'{v}.set(1, fresh.copy())'],
                'push': [f'{v}.push(fresh.copy())'],
                'other': [f'{other}.clear()'],
                'none': [], 'after': []}.get(change)

    three = '[Part(3), Part(4), Part(5)]'
    if place == 'global':
        w(f'var gv: [Part; <=4] = {three}')
        w(f'var gw: [Part; <=4] = {three}')
        w('func change() {')
        if fresh():
            w(f'    {fresh()}')
        for s in steps('gv', 'gw'):
            w(f'    {s}')
        w('}')
        w('func run() -> Int {')
        w(f'    return {call("gv")}')
        w('}')
        run, after = 'run()', 'gv.clear()'
    else:
        inner = place == 'optional'
        if inner:
            w('object Inner {')
            w('    var v: [Part; <=4]')
            w('    var w: [Part; <=4]')
            w('    init(k: Int) {')
            w(f'        self.w = {three}')
            w('        if k == 0 { self.v = [Part(7)] } else {')
            w(f'            if k == 2 {{ self.v = [Part(7), Part(8)] }} else {{ self.v = {three} }}')
            w('        }')
            w('    }')
            # what the change does, written where the vector is a field of
            # `self`: the test of an optional field does not hold up to a
            # call in the statement that uses it
            w('    func apply() {')
            if change not in ('whole', 'wholelong', 'null'):
                if fresh():
                    w(f'        {fresh()}')
                for s in steps('self.v', 'self.w'):
                    w(f'        {s}')
            w('    }')
            w('}')
        w('object Desk {')
        w('    var w: [Part; <=4]')
        if inner:
            w('    var i: Inner?')
        else:
            w('    var v: [Part; <=4]')
        w('    init(k: Int) {')
        w(f'        self.w = {three}')
        if inner:
            w('        self.i = Inner(k)')
        else:
            w('        if k == 0 { self.v = [Part(7)] } else {')
            w(f'            if k == 2 {{ self.v = [Part(7), Part(8)] }} else {{ self.v = {three} }}')
            w('        }')
        w('    }')
        w('    func run() -> Int {')
        if inner:
            w(f'        if self.i != null {{ return {call("self.i.v")} }}')
            w('        return -1')
        else:
            w(f'        return {call("self.v")}')
        w('    }')
        w('    func set() {')
        if change == 'whole':
            if inner:
                w('        self.i = Inner(0)')
        elif change == 'wholelong':
            if inner:
                w('        self.i = Inner(2)')
        elif change == 'null':
            w('        self.i = null')
        elif change not in ('outer', 'outerbefore', 'outerinsert'):
            if inner:
                w('        if self.i != null { self.i.apply() }')
            else:
                if fresh():
                    w(f'        {fresh()}')
                for s in steps('self.v', 'self.w'):
                    w(f'        {s}')
        w('    }')
        w('    func empty() {')
        if inner:
            w('        if self.i != null { self.i.v.clear() }')
        else:
            w('        self.v.clear()')
        w('    }')
        w('}')
        replaced = change in ('whole', 'wholelong') and not inner
        k = 0 if change == 'whole' else 2
        if place in ('elem', 'viewed'):
            w('var ds: [Desk] = [Desk(1), Desk(1)]')
            w('func change() {')
            w(f'    ds[0] = Desk({k})' if replaced else '    ds[0].set()')
            w('}')
            w('func run() -> Int {')
            if place == 'viewed':
                w('    val seen = ds.view()')
            w(f'    return {call("seen[0].v" if place == "viewed" else "ds[0].v")}')
            w('}')
            run, after = 'run()', 'ds[0].empty()'
        elif place == 'nested':
            w('var gs: [Desk; <=3] = [Desk(1), Desk(1)]')
            w('func change() {')
            if change == 'outer':
                w('    gs.pop()')
            elif change == 'outerbefore':
                w('    gs.remove(0)')
            elif change == 'outerinsert':
                w('    gs.insert(0, Desk(1))')
            else:
                w(f'    gs[1] = Desk({k})' if replaced else '    gs[1].set()')
            w('}')
            w('func run() -> Int {')
            w(f'    return {call("gs[1].v")}')
            w('}')
            run, after = 'run()', 'gs[1].empty()'
        else:
            w('var gd: Desk = Desk(1)')
            w('func change() {')
            w(f'    gd = Desk({k})' if replaced else '    gd.set()')
            w('}')
            w('func run() -> Int {')
            if place == 'field':
                w(f'    return {call("gd.v")}')
            else:
                w('    return gd.run()')
            w('}')
            run, after = 'run()', 'gd.empty()'
    w('func main() {')
    w('    println("before")')
    w(f'    println("{{{run}}}")')
    if change == 'after':
        w(f'    {after}')
    w('    println("done")')
    w('}')

    src = '\n'.join(out) + '\n'
    if change in STOPS:
        if change in MOVED:
            return src, None, MOVED_MESSAGE
        # (a pointer argument does not pin the optional, #2806: the pin of
        # the element is what stops the program)
        return src, None, NULL_MESSAGE if change == 'null' and use not in ('ptr', 'optptr') else MESSAGE
    else:
        n = SLOT[change]
    text = len(TEXT) + len(str(n))
    if use == 'part':
        want = n + 1 + (text if own else 0)
    else:
        changes = 0 if use in ('ptr', 'optptr', 'later') else 1
        want = (n + changes) + n + ((text + n + 2 * n) if own else 0)
    return src, f'{want}\ndone\n', None


def run_one(args):
    ironc, work, name, src, want, message, valgrind, release = args
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as fh:
        fh.write(src)
    exe = os.path.join(work, name + '.bin')
    for mode in (('--borrow-check=off',), ('--borrow-check=on',), ('--borrow-check=strict',)):
        chk = subprocess.run([ironc, 'check', *mode, path], capture_output=True, text=True, timeout=120)
        if chk.returncode != 0:
            # where the checker runs it may see the change (E0377)
            if '--borrow-check=off' not in mode and 'error[E0377]' in chk.stdout + chk.stderr:
                continue
            return name, 'check', f'{" ".join(mode) or "default"}: {(chk.stdout + chk.stderr)[:600]}'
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
        if run.returncode in (134, -6) and message in run.stderr and run.stdout == 'before\n' and not memory:
            return name, 'ok', ''
        return name, 'not stopped', f'exit {run.returncode}: {run.stdout[-200:]!r} {run.stderr[:400]!r}'
    if run.returncode == 0 and run.stdout == 'before\n' + want and not memory:
        return name, 'ok', ''
    return name, 'wrong run', f'exit {run.returncode}: {run.stdout[-200:]!r}, wanted {want!r} {run.stderr[:400]!r}'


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
        print('bounded_pin_matrix SKIPPED (no valgrind)')
        return 0
    work = a.keep or tempfile.mkdtemp(prefix='bounded_pin_matrix_')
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
                    src, want, message = made
                    stops += want is None
                    runs += want is not None
                    # each build gets a directory of its own (.iron-build)
                    d = os.path.join(work, name)
                    os.makedirs(d, exist_ok=True)
                    jobs.append((os.path.abspath(a.ironc), d, name, src, want, message, valgrind, a.release))
    failed = []
    broken = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.jobs)) as pool:
        for name, status, detail in pool.map(run_one, jobs):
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
        print(f'bounded_pin_matrix: {broken} of {stops} programs built to stop do not stop, '
              f'{len(failed)} other failures')
        return 0 if broken > 0 and not failed else 1
    if failed:
        print(f'bounded_pin_matrix FAILED: {len(failed)} of {len(jobs)} programs')
        return 1
    if not a.only and (stops < 500 or runs < 900):
        print(f'bounded_pin_matrix FAILED: only {stops} stops and {runs} runs generated')
        return 1
    print(f'bounded_pin_matrix OK ({stops} stop, {runs} run as computed)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
