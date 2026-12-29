#!/usr/bin/env python3
"""A call given an address inside an interface value that an `is` test
narrowed, while the place is replaced (#2849): every combination of where
the interface value is, how the call is given a part of the implementor,
what is done to the place while the call is on its way, and how the
interface value keeps the implementor.

A place of interface type keeps its implementor in its own bytes, or
behind a pointer it owns when the implementor is a large one. Once
`if place is Sq` has narrowed it, a method that changes its receiver, a
`var` parameter and a pointer parameter are given an address in the
implementor. The program must stop if and only if the interface value is
replaced or released while the call still runs (iron_runtime.h,
iron_narrow_pin), and must print what this script computes otherwise.

  place   selffield  a field of `self`; the object is a global
          optfield   a field of type `Shape?` of `self`
          nested     a field of an object that is a field of `self`
          handle     a field of an object behind a `shared` handle that
                     is a field of `self`
          selfhandle a field of `self`; the object is behind a `shared`
                     handle
          optholder  a field of the value of an optional field of `self`
          elemself   a field of `self`; the object is an element of a
                     list
          inner      a field of the implementor of another narrowed
                     interface field
          (An `is` test narrows a path of fields from `self` and nothing
          else that other code can reach: a global, a `var` parameter and
          an element are not narrowed, E0348.)
  use     part      a field of the implementor as the receiver of a
                    method that changes it
          deep      a field of a field as the receiver
          whole     the implementor as the receiver of a method of its
                    own that changes it
          vararg    a field as the argument of a `var` parameter
          varwhole  the implementor as the argument of a `var` parameter
          ptr       a field as the argument of a `*T` parameter
          ptrwhole  the implementor as the argument of a `*T` parameter
          arrelem   an element of an array of fixed size in the
                    implementor as the receiver
          bvelem    an element of a bounded vector in the implementor as
                    the receiver
          optpart   the value of an optional field of the implementor as
                    the receiver
          reader    a field as the receiver of a `readonly` method
          byvalue   a field as an argument taken by value
          ifacereader a field of interface type as the receiver of a
                    `readonly` method of its interface
          ifacevalue a field of interface type as an argument taken by
                    value
  change  other     the place is assigned another implementor        stops
          holder    what the place lies in is replaced by a value
                    whose place holds another implementor            stops
          lambda    another implementor, assigned through a function
                    value                                            stops
          null      the place is set to null (place optfield)        stops
          same      the place is assigned the same implementor again stops
          holdersame what the place lies in is replaced by a value
                    whose place holds the same implementor           stops
          elsewhere the same field of another object is assigned
                    another implementor                              runs
          none      nothing                                          runs
          after     another implementor, after the call              runs
          (`holder` and `holdersame` run where the place is behind a
          handle and the call is a method or has a `var` parameter: the
          call keeps the object the handle named.)
  layout  inline    the implementor is kept in the interface value
          boxed     the interface has a small implementor as well, and
                    the large one is kept behind a pointer (places
                    selffield, handle and inner)

`reader` and `byvalue` are not given an address: they read a copy that
shares what the implementor owns, and the call pins the list it owns
(the hold of an operand). A change that releases the implementor stops
there, with the panic of a pinned list.

`ifacereader` and `ifacevalue` lend a part of the implementor that is an
interface value itself, to a `readonly` method called through its
interface and to a parameter taken by value. The part is held where it
lies for the call (the hold of a place): what releases it there parks
it, and every change runs.

Each program is checked (it must pass `check`; what `strict` must say of it
is in strict_verdict), built and run under valgrind: a stop must be the
panic after the line "before", with no memory error; a run must print the
computed number, with no memory error and no leak.

Usage: narrowed_iface_pin_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--no-valgrind] [--expect-broken] [--release]
--expect-broken: for a compiler without the fix; counts the programs built
to stop that do not stop and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

MESSAGE = 'an interface value was replaced while a call that uses its implementor is running'
LIST_MESSAGE = 'list changed while a pointer to one of its elements is in use'
PLACES = ('selffield', 'optfield', 'nested', 'handle', 'selfhandle', 'optholder', 'elemself', 'inner')
USES = ('part', 'deep', 'whole', 'vararg', 'varwhole', 'ptr', 'ptrwhole', 'arrelem', 'bvelem',
        'optpart', 'reader', 'byvalue', 'ifacereader', 'ifacevalue')
STOPS = ('other', 'holder', 'lambda', 'null', 'same', 'holdersame')
RUNS = ('elsewhere', 'none', 'after')
LAYOUTS = ('inline', 'boxed')
BOXED_PLACES = ('selffield', 'handle', 'inner')
CHANGES = STOPS + RUNS
COPIED = ('reader', 'byvalue')
HELD = ('ifacereader', 'ifacevalue')
MARK = 'a mark long enough for the heap: '
TEXT = 'name number long enough for the heap: '

# Combinations that are held to what they do today, each on an open issue:
# (place, use, change, layout) -> issue number. A cell listed here must still fail,
# so that the fix of its issue takes it off the list.
GAPS = {}


def program(place, use, change, layout):
    """The source, and what it prints after "before" or the panic it stops
    with. None for a combination that cannot be written."""
    if change == 'null' and place != 'optfield':
        return None
    if layout == 'boxed' and place not in BOXED_PLACES:
        return None
    out = []
    w = out.append
    w(f'-- generated by narrowed_iface_pin_matrix.py: {place} {use} {change} {layout}')
    w('object In {')
    w('    var k: Int')
    w('    var tag: String')
    w(f'    init(k: Int) {{ self.k = k  self.tag = "{TEXT}{{k}}" }}')
    w('    func go() -> Int {')
    w('        change()')
    w('        self.k += 1')
    w('        return self.k + self.tag.len()')
    w('    }')
    w('}')
    w('object El {')
    w('    var n: Int')
    w('    var xs: [Int]')
    w('    var deep: In')
    w('    init(k: Int) { self.n = k  self.xs = [k, k, k]  self.deep = In(k) }')
    w('    func go() -> Int {')
    w('        change()')
    w('        self.n += 1')
    w('        return self.n + self.xs.sum()')
    w('    }')
    w('    readonly func read() -> Int {')
    w('        change()')
    w('        return self.n + 1 + self.xs.sum()')
    w('    }')
    w('}')
    w('interface Mark { readonly func code() -> Int }')
    w('object Tag impl Mark {')
    w('    var name: String')
    w(f'    init(k: Int) {{ self.name = "{MARK}{{k}}" }}')
    w('    readonly func code() -> Int {')
    w('        change()')
    w('        return self.name.len()')
    w('    }')
    w('}')
    w('object Blank impl Mark {')
    w('    var z: Int')
    w('    init() { self.z = 0 }')
    w('    readonly func code() -> Int { return self.z }')
    w('}')
    w('var gblank: Mark = Blank()')
    w('interface Shape { readonly func area() -> Int }')
    w('object Sq impl Shape {')
    w('    var e: El')
    w('    var mk: Mark')
    w('    var arr: [El; 2]')
    w('    var bv: [El; <=3]')
    w('    var o: El?')
    w('    init(k: Int) {')
    w('        self.e = El(k)')
    w('        self.mk = Tag(k)')
    w('        self.arr = [El(k), El(k)]')
    w('        self.bv = [El(k), El(k)]')
    w('        self.o = El(k)')
    w('    }')
    w('    readonly func area() -> Int { return 1 }')
    w('    func own() -> Int {')
    w('        change()')
    w('        self.e.n += 1')
    w('        return self.e.n + self.e.xs.sum()')
    w('    }')
    w('}')
    w('object Other impl Shape {')
    w('    var a: Int')
    w('    var b: Int')
    w('    var c: Int')
    w('    var d: Int')
    w('    var f: Int')
    w('    var g: Int')
    w('    init() { self.a = 6666  self.b = 6666  self.c = 6666  self.d = 6666  self.f = 6666  self.g = 6666 }')
    w('    readonly func area() -> Int { return self.a }')
    w('}')
    if layout == 'boxed':
        # A small implementor makes the large one a pointer in the union.
        w('object Dot impl Shape {')
        w('    var z: Int')
        w('    init() { self.z = 1 }')
        w('    readonly func area() -> Int { return self.z }')
        w('}')
        w('var gdot: Shape = Dot()')
    if place == 'inner':
        w('interface Outer { readonly func rim() -> Int }')
        w('object Wrap impl Outer {')
        w('    var shape: Shape')
        w('    init(k: Int) { if k == 0 { self.shape = Other() } else { self.shape = Sq(k) } }')
        w('    readonly func rim() -> Int { return 2 }')
        w('    func set(other: Bool) { if other { self.shape = Other() } else { self.shape = Sq(11) } }')
        w('}')
        w('object Bare impl Outer {')
        w('    var z: Int')
        w('    init() { self.z = 7777 }')
        w('    readonly func rim() -> Int { return self.z }')
        w('}')
    w('func bump(var p: El) -> Int {')
    w('    change()')
    w('    p.n += 1')
    w('    return p.n + p.xs.sum()')
    w('}')
    w('func bumpsq(var p: Sq) -> Int {')
    w('    change()')
    w('    p.e.n += 1')
    w('    return p.e.n + p.e.xs.sum()')
    w('}')
    w('func peek(p: *El) -> Int {')
    w('    change()')
    w('    return p.n + 1 + p.xs.sum()')
    w('}')
    w('func peeksq(p: *Sq) -> Int {')
    w('    change()')
    w('    return p.e.n + 1 + p.e.xs.sum()')
    w('}')
    w('func marked(m: Mark) -> Int {')
    w('    change()')
    w('    return m.code()')
    w('}')
    w('func taken(p: El) -> Int {')
    w('    change()')
    w('    return p.n + 1 + p.xs.sum()')
    w('}')

    # The object that holds the place, the method that makes the call and
    # the global the change reaches the place from. Only a path of fields
    # from `self` is narrowed (a global and a `var` parameter are not:
    # E0348), so the call is always made by a method.
    shape_type = {'optfield': 'Shape?', 'inner': 'Outer'}.get(place, 'Shape')
    in_desk = place in ('selffield', 'optfield', 'selfhandle', 'elemself', 'inner')
    if in_desk:
        x = 'self'
    elif place == 'nested':
        x = 'self.desk'
    elif place == 'handle':
        x = 'self.h'
    else:
        x = 'self.od'
    if place == 'inner':
        narrowed = f'{x}.shape.shape'
        test = f'if {x}.shape is Wrap {{ if {x}.shape.shape is Sq {{'
        close = '} }'
    else:
        narrowed = f'{x}.shape'
        test = f'if {x}.shape is Sq {{'
        close = '}'
    if place == 'optholder':
        test = f'if {x} != null {{ ' + test
        close += ' }'
    call = {
        'part': f'{narrowed}.e.go()',
        'deep': f'{narrowed}.e.deep.go()',
        'whole': f'{narrowed}.own()',
        'vararg': f'bump({narrowed}.e)',
        'varwhole': f'bumpsq({narrowed})',
        'ptr': f'peek({narrowed}.e)',
        'ptrwhole': f'peeksq({narrowed})',
        'arrelem': f'{narrowed}.arr[1].go()',
        'bvelem': f'{narrowed}.bv[1].go()',
        'optpart': f'{narrowed}.o.go()',
        'reader': f'{narrowed}.e.read()',
        'byvalue': f'taken({narrowed}.e)',
        'ifacereader': f'{narrowed}.mk.code()',
        'ifacevalue': f'marked({narrowed}.mk)',
    }[use]
    body = ['    func run() -> Int {']
    if use == 'optpart':
        body.append(f'        {test} if {narrowed}.o != null {{ return {call} }} {close}')
    else:
        body.append(f'        {test} return {call} {close}')
    body.append('        return -1')
    body.append('    }')
    w('object Desk {')
    w(f'    var shape: {shape_type}')
    w('    var id: Int')
    w('    init(k: Int) {')
    w('        self.id = k')
    if place == 'inner':
        w('        self.shape = Wrap(k)')
    else:
        w('        if k == 0 { self.shape = Other() } else { self.shape = Sq(k) }')
    w('    }')
    if place == 'inner':
        # The inner place is the field of the Wrap.
        w('    func inner_set(other: Bool) {')
        w('        if self.shape is Wrap { self.shape.set(other) }')
        w('    }')
    if place == 'optholder':
        w('    func set(k: Int) { if k == 0 { self.shape = Other() } else { self.shape = Sq(k) } }')
    if in_desk:
        for line in body:
            w(line)
    w('}')
    if not in_desk:
        w('object Root {')
        if place == 'nested':
            w('    var desk: Desk')
            w('    init() { self.desk = Desk(5) }')
        elif place == 'handle':
            w('    var h: shared Desk')
            w('    init() { self.h = shared Desk(5) }')
        else:
            w('    var od: Desk?')
            w('    init() { self.od = Desk(5) }')
            w('    func set_shape(k: Int) {')
            w('        if self.od != null { self.od.set(k) }')
            w('    }')
        for line in body:
            w(line)
        w('}')

    # The globals. `holder` names the Desk, `runner` the object whose
    # method makes the call.
    if place in ('selffield', 'optfield', 'inner'):
        w('var gd: Desk = Desk(5)')
        holder = runner = 'gd'
    elif place == 'selfhandle':
        w('var gh: shared Desk = shared Desk(5)')
        holder = runner = 'gh'
    elif place == 'elemself':
        w('var gds: [Desk] = [Desk(7), Desk(5)]')
        holder = runner = 'gds[1]'
    else:
        w('var gr: Root = Root()')
        runner = 'gr'
        holder = {'nested': 'gr.desk', 'handle': 'gr.h', 'optholder': 'gr.od'}[place]
    shared = place in ('handle', 'selfhandle')
    w('var gother: Desk = Desk(9)')
    w('var armed: Bool = false')
    w('var gf: func() -> Void = func() {}')
    if place == 'optholder':
        assign_other = 'gr.set_shape(0)'
        assign_same = 'gr.set_shape(11)'
    elif place == 'inner':
        assign_other = f'{holder}.inner_set(true)'
        assign_same = f'{holder}.inner_set(false)'
    else:
        assign_other = f'{holder}.shape = Other()'
        assign_same = f'{holder}.shape = Sq(11)'
    w(f'func replace_it() {{ {assign_other} }}')
    w('func change() {')
    w('    if not armed { return }')
    w('    armed = false')
    if change == 'other':
        w(f'    {assign_other}')
    elif change == 'holder':
        w(f'    {holder} = {"shared " if shared else ""}Desk(0)')
    elif change == 'lambda':
        w('    gf()')
    elif change == 'null':
        w(f'    {holder}.shape = null')
    elif change == 'same':
        w(f'    {assign_same}')
    elif change == 'holdersame':
        w(f'    {holder} = {"shared " if shared else ""}Desk(11)')
    elif change == 'elsewhere':
        w(f'    gother.shape = {"Bare()" if place == "inner" else "Other()"}')
    w('}')
    w('func main() {')
    if change == 'lambda':
        w('    gf = replace_it')
    w('    armed = true')
    w('    println("before")')
    w(f'    val r = {runner}.run()')
    w('    println("{r}")')
    if change == 'after':
        w(f'    {assign_other}')
    w('    println("{gother.id}")')
    w('}')

    # What it prints.
    copied = use in COPIED
    # A method and a `var` parameter keep the object behind the handle
    # on the way for the call; a pointer argument and a copy do not, and
    # the release of the object releases the interface value.
    # (Where `self` is behind the handle, the call of `run` keeps it.)
    kept = change in ('holder', 'holdersame') and (
        place == 'selfhandle' or
        (place == 'handle' and not copied and use not in ('ptr', 'ptrwhole')))
    if use in HELD:
        # The interface value in the implementor is held for the call
        # where it lies: what releases it there parks it, and the call
        # goes on with the value it was given.
        return '\n'.join(out) + '\n', ('run', str(len(MARK) + 1))
    if change in STOPS and not kept:
        return '\n'.join(out) + '\n', ('stop', LIST_MESSAGE if copied else MESSAGE)
    if use == 'deep':
        result = 5 + 1 + len(TEXT) + 1
    else:
        result = 5 + 1 + 3 * 5
    return '\n'.join(out) + '\n', ('run', str(result))


def strict_verdict(args, cell, want, src, work):
    """What is wrong with the verdict of --borrow-check=strict, or None
    (#3447). Strict refuses every program that stops: the change is seen
    (E0377), or nothing shows that it cannot happen (E0381). A program whose
    call replaces no value is accepted. The others change another place or
    a value the call keeps, which strict need not be able to tell."""
    _, use, change, _ = cell
    res = subprocess.run([args.ironc, 'check', '--borrow-check=strict', src], cwd=work,
                         capture_output=True, text=True, timeout=300)
    codes = set(re.findall(r'error\[(E\d+)\]', res.stdout + res.stderr))
    if codes - {'E0377', 'E0381'}:
        return 'strict rejects it for another reason:\n' + res.stdout + res.stderr
    if want == 'stop' and not codes:
        return 'strict accepts a program that stops'
    if change in ('none', 'after') and use not in HELD and codes:
        return 'strict rejects a call that replaces nothing:\n' + res.stdout + res.stderr
    return None


def run_one(args, cell):
    place, use, change, layout = cell
    made = program(place, use, change, layout)
    name = f'{place}_{use}_{change}' + ('_boxed' if layout == 'boxed' else '')
    if made is None:
        return name, 'skip', ''
    source, (want, detail) = made
    work = os.path.join(args.work, name)
    os.makedirs(work, exist_ok=True)
    src = os.path.join(work, name + '.iron')
    with open(src, 'w') as fh:
        fh.write(source)
    exe = os.path.join(work, name + '.bin')
    try:
        chk = subprocess.run([args.ironc, 'check', '--borrow-check=off', src], cwd=work, capture_output=True, text=True, timeout=300)
        if chk.returncode != 0:
            return name, 'fail', 'check rejects it:\n' + chk.stdout + chk.stderr
        wrong = strict_verdict(args, cell, want, src, work)
        if wrong:
            return name, 'fail', wrong
        cmd = [args.ironc, 'build', '--borrow-check=off', src, '-o', exe]
        if args.release:
            cmd.insert(2, '--release')
        bld = subprocess.run(cmd, cwd=work, capture_output=True, text=True, timeout=600)
        if bld.returncode != 0:
            return name, 'fail', 'does not build:\n' + bld.stdout + bld.stderr
        run = [exe]
        if not args.no_valgrind:
            # (A program that stops releases nothing.)
            leaks = [] if want == 'stop' else ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect']
            run = ['valgrind', '-q', '--error-exitcode=77'] + leaks + run
        res = subprocess.run(run, cwd=work, capture_output=True, text=True, errors='replace', timeout=600,
                             preexec_fn=lambda: __import__('resource').setrlimit(
                                 __import__('resource').RLIMIT_CORE, (0, 0)))
    except subprocess.TimeoutExpired:
        return name, 'fail', 'timed out'
    lines = res.stdout.splitlines()
    memory = [ln for ln in res.stderr.splitlines() if ln.startswith('==')]
    if want == 'stop':
        if res.returncode != -6 and res.returncode != 134:
            return name, 'fail', f'built to stop, exit {res.returncode}:\n{res.stdout}{res.stderr[-1500:]}'
        if detail not in res.stderr:
            return name, 'fail', f'stopped by something else:\n{res.stderr[-1500:]}'
        if memory:
            return name, 'fail', 'memory error before the stop:\n' + '\n'.join(memory[:12])
        if not lines or lines[-1] != 'before':
            return name, 'fail', f'stopped somewhere else:\n{res.stdout}'
        return name, 'stop', ''
    if res.returncode != 0 or memory:
        return name, 'fail', f'built to run, exit {res.returncode}:\n{res.stdout}{res.stderr[-1500:]}'
    if len(lines) < 2 or lines[0] != 'before' or lines[1] != detail:
        return name, 'fail', f'expected {detail} after "before":\n{res.stdout}'
    return name, 'run', ''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    ap.add_argument('--release', action='store_true')
    args = ap.parse_args()
    args.ironc = os.path.abspath(args.ironc)
    if not args.no_valgrind and shutil.which('valgrind') is None:
        print('narrowed_iface_pin_matrix SKIPPED (no valgrind)')
        return 0
    args.work = os.path.abspath(args.keep) if args.keep else tempfile.mkdtemp(prefix='narrowed_iface_pin_')
    os.makedirs(args.work, exist_ok=True)
    cells = [(p, u, c, l) for l in LAYOUTS for p in PLACES for u in USES for c in CHANGES
             if args.only in f'{p}_{u}_{c}' + ('_boxed' if l == 'boxed' else '')]
    counts = {'stop': 0, 'run': 0, 'skip': 0, 'fail': 0, 'gap': 0}
    failures = []
    unkept = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for cell, (name, what, text) in zip(cells, pool.map(lambda c: run_one(args, c), cells)):
            if cell in GAPS:
                if what == 'fail':
                    counts['gap'] += 1
                else:
                    unkept.append((name, GAPS[cell]))
                continue
            counts[what] += 1
            if what == 'fail':
                failures.append((name, text))
    if not args.keep:
        shutil.rmtree(args.work, ignore_errors=True)
    total = sum(counts.values())
    print(f'{total} cells: {counts["stop"]} stop, {counts["run"]} run, {counts["gap"]} held on an open issue, '
          f'{counts["skip"]} cannot be written, {counts["fail"]} fail')
    if args.expect_broken:
        for name, text in failures:
            print(f'  broken: {name}: {text.splitlines()[0] if text else ""}')
        if not failures:
            print('FAIL: --expect-broken and every cell passes')
            return 1
        print('narrowed_iface_pin_matrix OK (broken as expected)')
        return 0
    for name, text in failures[:400]:
        print(f'FAIL {name}: {text}')
    for name, issue in unkept:
        print(f'FAIL {name}: listed as a gap of #{issue} and passes: take it off GAPS')
    if failures or unkept:
        return 1
    if not args.only and (counts['stop'] < 600 or counts['run'] < 600):
        print('FAIL: too few cells ran')
        return 1
    print('narrowed_iface_pin_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
