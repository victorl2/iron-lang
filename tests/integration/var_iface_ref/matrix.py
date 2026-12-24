#!/usr/bin/env python3
"""A `var` parameter of interface type that is given a descriptor of its place (#2585).

The caller of `f(var l: Link)` does not always hand over the address of an
interface value. For an element of a list of interface values it hands
over the list and the position (the list keeps each implementor in its own
array), and for an object of a concrete type the address of that object.
Code that took the bytes behind the parameter for the value was wrong in
four places: the keep of the value lent on by value (the callee read freed
memory, or an object declared `nocopy` as it was), a lambda that read the
captured parameter (a type match took the wrong arm), a lambda that
assigned it (the assignment was lost) and the release before an assignment
through a parameter bound to a concrete object (the old object leaked).

This writes one program for every combination of

  impl    the implementor: `plain` (a String), `nocopy` (an object declared
          nocopy that owns nothing), `nocopy_str` (one that owns a String),
          `drop` (an object with a drop block), `list` (a list the method
          writes into), and `big_plain`, `big_nocopy`, which the interface
          value keeps behind a pointer
  place   what the parameter is bound to: `row` (an element of a list of
          interface values), `row_field` (the same in a field of a global),
          `concrete` (a variable of the implementor's type),
          `concrete_field`, `concrete_elem` (a field, an element of a list
          of the implementor's type), and as controls `variable` (a
          variable of interface type) and `fixed` (an element of an array
          of fixed size), which are given by their address
  way     how the function lends the parameter on by value and who changes
          the place: `lambda` (a lambda that captured the parameter),
          `given` (a function value of the caller that names the place),
          `second` (through a second `var` parameter), `handed` (a function
          that is given the parameter), `nested` (the call is in a lambda),
          and the ways that lend nothing: `reads` (a lambda takes a type
          match on the captured parameter and gives it to a function by
          value) and `assigns` (a lambda assigns it)
  change  what is done under the call: `method` (a method changes the
          object where it is), `assign` (the value is replaced), `none`

builds each in the default mode and runs it under valgrind. A program

  - never makes a memory error and loses no memory (a large implementor
    read through a `var` parameter still leaks its copy, #2051: the
    `big_*` programs of the way `reads`, where a lambda reads the
    parameter, are held to no invalid read only);
  - ends normally, or is stopped by one of the stops the language has;
  - where a method changes an implementor that is or holds an object
    declared nocopy, or writes into its list, while the callee reads its
    copy: is stopped with "an object that is in use was changed", for
    every place (a large implementor in a `variable` or a `fixed` array
    is read where it is or stopped, as before);
  - where it ends normally, the callee read the value as it was at the
    call and the place holds what the change left;
  - `reads`: the type match and the function see the implementor that is
    in the place; `assigns`: the place holds the new value afterwards.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-broken] [--verdicts]

--expect-broken is for a compiler from before the change: failures are
counted and the run passes when there is at least one. --verdicts prints
the verdict of every program, to compare two compilers.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

CHANGED = 'an object that is in use was changed'
LIST_CHANGED = 'a value that is in use was changed'
RELEASED = 'a part of a value that is in use was released'
PINNED = 'list changed while'
STOPS = (CHANGED, LIST_CHANGED, RELEASED, PINNED)

BIG_FIELDS = ''.join(f'    var f{i}: Int\n' for i in range(8))
BIG_INIT = ''.join(f'  self.f{i} = {i}' for i in range(8))

# impl -> (declarations of Conn and Tcp, does a changed copy stop, large)
IMPLS = {}


def conn_named(nocopy, drop):
    return (('nocopy ' if nocopy else '') + 'object Conn {\n    var name: String\n'
            '    init(i: Int) { self.name = "connection number {i} long enough for the heap" }\n'
            + ('    drop { println("drop <{self.name}>") }\n' if drop else '') + '}\n')


def tcp_named(big):
    return ('object Tcp impl Link {\n    var c: Conn\n' + (BIG_FIELDS if big else '') +
            '    init(i: Int) { self.c = Conn(i)' + (BIG_INIT if big else '') + ' }\n'
            '    readonly func state() -> String { return self.c.name }\n'
            '    func close() { self.c.name = "closed {self.c.name}" }\n}\n')


IMPLS['plain'] = (conn_named(False, False) + tcp_named(False), False, False)
IMPLS['nocopy_str'] = (conn_named(True, False) + tcp_named(False), True, False)
IMPLS['drop'] = (conn_named(False, True) + tcp_named(False), False, False)
IMPLS['big_plain'] = (conn_named(False, False) + tcp_named(True), False, True)
IMPLS['big_nocopy'] = (conn_named(True, False) + tcp_named(True), True, True)
IMPLS['nocopy'] = (
    'nocopy object Conn {\n    var open: Bool\n    var id: Int\n'
    '    init(i: Int) { self.open = true  self.id = i }\n'
    '    func close() { self.open = false }\n}\n'
    'object Tcp impl Link {\n    var c: Conn\n    init(i: Int) { self.c = Conn(i) }\n'
    '    readonly func state() -> String { if self.c.open { return "open {self.c.id}" }  return "closed {self.c.id}" }\n'
    '    func close() { self.c.close() }\n}\n', True, False)
IMPLS['list'] = (
    'object Tcp impl Link {\n    var items: [Int]\n    var id: Int\n'
    '    init(i: Int) { self.items = [i]  self.id = i }\n'
    '    readonly func state() -> String { return "list {self.id} of {self.items.len()} sum {self.items[0]}" }\n'
    '    func close() { self.items[0] = self.items[0] + 100  self.id = self.id + 100 }\n}\n', True, False)

# place -> (declarations, statements of main, the place, how main reads it afterwards)
PLACES = {
    'row': ('', 'var xs: [Link] = [Udp(), Tcp(1), Tcp(2)]', 'xs[1]', 'xs[1].state()'),
    'row_field': ('object Hub {\n    var links: [Link]\n    init() { self.links = [Udp(), Tcp(1), Tcp(2)] }\n}\n'
                  'var hub: Hub = Hub()\n', '', 'hub.links[1]', 'hub.links[1].state()'),
    'concrete': ('', 'var t = Tcp(1)', 't', 't.state()'),
    'concrete_field': ('object Holder {\n    var t: Tcp\n    init() { self.t = Tcp(1) }\n}\n'
                       'var holder: Holder = Holder()\n', '', 'holder.t', 'holder.t.state()'),
    'concrete_elem': ('', 'var ts: [Tcp] = [Tcp(0), Tcp(1)]', 'ts[1]', 'ts[1].state()'),
    'variable': ('', 'var v: Link = Tcp(1)', 'v', 'v.state()'),
    'fixed': ('var fa: [Link; 2] = [Udp(), Tcp(1)]\n', '', 'fa[1]', 'fa[1].state()'),
}
DESCRIPTORS = ('row', 'row_field', 'concrete', 'concrete_field', 'concrete_elem')

CHANGES = {'method': '@X@.close()', 'assign': '@X@ = Tcp(9)', 'none': 'noop()'}

# way -> (functions; `@CH@` is the change written on `l`), the call; `@P@` the place, `@CHP@` the change on it
WAYS = {
    'lambda': ('func way(var l: Link) -> String {\n    return use(l, func() { @CH@ })\n}\n', 'way(@P@)'),
    'given': ('func way(var l: Link, f: func() -> Void) -> String { return use(l, f) }\n',
              'way(@P@, func() { @CHP@ })'),
    'second': ('func inner(var l: Link) -> String {\n    return use(l, func() { @CH@ })\n}\n'
               'func way(var l: Link) -> String { return inner(l) }\n', 'way(@P@)'),
    'handed': ('func change(var l: Link) { @CH@ }\n'
               'func way(var l: Link) -> String {\n    return use(l, func() { change(l) })\n}\n', 'way(@P@)'),
    'nested': ('func way(var l: Link) -> String {\n    var r = ""\n'
               '    run(func() { r = use(l, func() { @CH@ }) })\n    return r\n}\n', 'way(@P@)'),
    'reads': ('func kind(l: Link) -> String {\n    match l {\n        Tcp(t) -> { return "tcp {t.state()}" }\n'
              '        Udp(u) -> { return "udp" }\n    }\n    return "none"\n}\n'
              'func way(var l: Link) -> String {\n    var r = ""\n    run(func() {\n        match l {\n'
              '            Tcp(t) -> { r = "arm tcp, {kind(l)}" }\n            Udp(u) -> { r = "arm udp, {kind(l)}" }\n'
              '        }\n    })\n    return r\n}\n', 'way(@P@)'),
    'assigns': ('func way(var l: Link) -> String {\n    run(func() { l = Tcp(9) })\n    return l.state()\n}\n',
                'way(@P@)'),
}

PRELUDE = ('interface Link {\n    readonly func state() -> String\n    func close()\n}\n'
           'object Udp impl Link {\n    var n: Int\n    init() { self.n = 0 }\n'
           '    readonly func state() -> String { return "udp {self.n}" }\n    func close() { self.n = self.n + 1 }\n}\n')
TAIL = ('func noop() { }\nfunc run(f: func() -> Void) { f() }\n'
        'func use(l: Link, f: func() -> Void) -> String {\n    f()\n    return l.state()\n}\n')


def programs():
    out = []
    for impl in IMPLS:
        for place in PLACES:
            for way in WAYS:
                changes = ('none',) if way in ('reads', 'assigns') else CHANGES
                for change in changes:
                    out.append((impl, place, way, change))
    return out


def name_of(case):
    return '_'.join(case)


def source(case):
    impl, place, way, change = case
    decls, setup, p, read = PLACES[place]
    funcs, call = WAYS[way]
    ch = CHANGES[change]
    funcs = funcs.replace('@CH@', ch.replace('@X@', 'l'))
    call = call.replace('@CHP@', ch.replace('@X@', p)).replace('@P@', p)
    return (PRELUDE + IMPLS[impl][0] + TAIL + decls + funcs + 'func main() {\n'
            + (f'    {setup}\n' if setup else '') + '    println("before")\n'
            + f'    val got = {call}\n    println("callee <{{got}}>")\n    println("after <{{{read}}}>")\n'
            + '    println("end")\n}\n')


def state_of(impl, i, closed):
    """What state() returns for Tcp(i), after close() when `closed`."""
    if impl == 'nocopy':
        return ('closed ' if closed else 'open ') + str(i)
    if impl == 'list':
        return f'list {i + 100} of 1 sum {i + 100}' if closed else f'list {i} of 1 sum {i}'
    s = f'connection number {i} long enough for the heap'
    return 'closed ' + s if closed else s


def expected(case):
    """('stop', message) or ('ok', callee line, after line)."""
    impl, place, way, change = case
    _, stops, big = IMPLS[impl]
    was = state_of(impl, 1, False)
    if way == 'reads':
        return ('ok', f'arm tcp, tcp {was}', was)
    if way == 'assigns':
        new = state_of(impl, 9, False)
        return ('ok', new, new)
    if change == 'none':
        return ('ok', was, was)
    if change == 'assign':
        # An object of a concrete type has no entry to park the value it
        # held: the release of a part with a drop block, or of a list the
        # keep has pinned, stops there.
        if place.startswith('concrete') and impl == 'drop':
            return ('stop', RELEASED)
        if place.startswith('concrete') and impl == 'list':
            return ('stop', PINNED)
        # (and the assignment of an element of a list of the implementor's
        # type by its name stops for an implementor that is or holds an
        # object declared nocopy and owns memory)
        if place == 'concrete_elem' and way == 'given' and impl in ('nocopy_str', 'big_nocopy'):
            return ('stop', RELEASED)
        return ('ok', was, state_of(impl, 9, False))
    # a method changes the object where it is
    if impl == 'big_nocopy' and place not in DESCRIPTORS:
        # A large implementor in a place given by its address is read
        # where it is or stopped, as before (#2391): either, here.
        return ('either', CHANGED, state_of(impl, 1, True), state_of(impl, 1, True))
    if stops:
        return ('stop', LIST_CHANGED if impl == 'list' else CHANGED)
    return ('ok', was, state_of(impl, 1, True))


def run_one(ironc, workdir, case):
    name = name_of(case)
    src = os.path.join(workdir, name + '.iron')
    exe = os.path.join(workdir, name + '.bin')
    with open(src, 'w') as f:
        f.write(source(case))
    try:
        b = subprocess.run([ironc, 'build', src, '-o', exe], capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'BUILD-TIMEOUT', ''
    if b.returncode != 0:
        errs = [ln for ln in (b.stdout + b.stderr).splitlines() if ln.startswith('error')]
        return name, 'BUILD-FAILED', errs[0] if errs else ''
    try:
        r = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite',
                            '--error-exitcode=99', exe], capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'RUN-TIMEOUT', ''
    finally:
        pass
    out, err = r.stdout, r.stderr
    try:
        os.remove(exe)
    except OSError:
        pass
    invalid = 'Invalid read' in err or 'Invalid write' in err or 'Invalid free' in err or 'uninitialised' in err
    lost = 'definitely lost' in err
    if invalid:
        return name, 'MEMORY-ERROR', ''
    stop = next((s for s in STOPS if s in err), None)
    if stop:
        return name, 'stop', stop
    if 'iron:' in err or r.returncode not in (0, 99):
        first = next((ln for ln in err.splitlines() if ln.startswith('iron:')), f'exit {r.returncode}')
        return name, 'ABORT', first
    if lost and not (IMPLS[case[0]][2] and case[2] == 'reads'):
        return name, 'LEAK', ''
    callee = next((ln[8:-1] for ln in out.splitlines() if ln.startswith('callee <')), None)
    after = next((ln[7:-1] for ln in out.splitlines() if ln.startswith('after <')), None)
    if callee is None or after is None or 'end' not in out.splitlines():
        return name, 'NO-OUTPUT', ''
    return name, 'ok', (callee, after)


def judge(case, verdict, detail):
    exp = expected(case)
    if exp[0] == 'either':
        exp = ('stop', exp[1]) if verdict == 'stop' else ('ok', exp[2], exp[3])
    if verdict == 'stop':
        if exp[0] == 'stop' and exp[1] == detail:
            return None
        return f'stopped ({detail}), expected {exp}'
    if verdict == 'ok':
        if exp[0] == 'ok' and (exp[1], exp[2]) == detail:
            return None
        return f'read {detail}, expected {exp}'
    return f'{verdict} {detail}'


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, workdir = args[0], args[1]
    jobs, stride, only = 4, 1, None
    flags = set()
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        else:
            flags.add(args[i]); i += 1
    cases = programs()
    if only:
        cases = [c for c in cases if only in name_of(c)]
    cases = cases[::stride]
    if '--list' in flags:
        for c in cases:
            print(name_of(c))
        return 0
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('var_iface_ref_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(workdir, exist_ok=True)
    by_name = {name_of(c): c for c in cases}
    failures = []
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for name, verdict, detail in pool.map(lambda c: run_one(ironc, workdir, c), cases):
            if '--verdicts' in flags:
                print(f'{name}: {verdict} {detail}')
            why = judge(by_name[name], verdict, detail)
            if why:
                failures.append((name, why))
    for name, why in failures:
        print(f'FAIL {name}: {why}')
    print(f'{len(cases)} programs, {len(failures)} failures')
    if '--expect-broken' in flags:
        if failures:
            print('var_iface_ref_matrix OK (failures expected from this compiler)')
            return 0
        print('var_iface_ref_matrix: no failure from a compiler that was expected to have some')
        return 1
    if failures:
        return 1
    print('var_iface_ref_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
