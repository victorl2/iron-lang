#!/usr/bin/env python3
"""A part of a `for` variable that is lent to a callee is a part of the
variable (#2388).

The variable of `for x in xs` is the bytes the element had when the round
started (manual 6.9.7), and the round keeps what they own. A part that is
never copied (a lock, a channel, a `Box`, a `nocopy` object, an interface
value or an enum that holds one) is lent to a callee by its address. The
address was that of the element where it lies whenever nothing else in the
round kept the variable in memory, and that of the variable when something
did (a method called on a part of it): one call read two different values
depending on a statement beside it, and on the optimizer.

This writes one program for every combination that makes sense of

  kind    what the element is and which part of it is lent (KINDS below):
          the part by its kind (lock, channel, box, `nocopy` object,
          interface value, enum) by the way it is reached (the variable
          itself, a field, a field of a field, an element of an array kept in
          the element, an optional)
  call    what the part is lent to: a function, a method, a function
          value read out of a field, a lambda in a local, a method reached
          through an interface, a function that makes the change itself
          and reads its parameter afterwards (`late`); and who lends it: a
          lambda that captures the variable and is run by a callee
          (`capture`), a task that captures it and is awaited in the round
          (`spawn`), whose env is given the address of the variable
  other   what else the round does with the variable: nothing, a method
          called on the same part after the call (`direct`), the same
          before the call (`before`), the part lent to the function
          before the call (`lent`)
  place   where the list is: a field of `self`, a global, a field of an
          object behind a `shared` handle, a parameter taken by value, a
          view of the field, an array of fixed size, a bounded vector
  change  the element of the round is replaced (`elem`), or the part that
          is lent is (`part`), by a function value the round runs before
          the call (inside the callee for `late`)

builds each without the checker and with every optimization pass left out
(IRON_LIR_SKIP=all), and runs the unchecked build under valgrind. A program

  - is accepted by `check` without the checker;
  - never makes a memory error and loses no memory;
  - prints the same in both builds;
  - prints, for every round, what the element held when the round started,
    for the call and for the method beside it alike, or
  - is stopped by the pin ("list changed while a pointer to one of its
    elements is in use") where the change frees the cell of a `Box` the
    variable reads (matrix.py, #2360), or
  - is stopped by the guard of the call ("a part of a value that is in
    use was released", #2390) where the callee itself (`late`) releases
    the part of the element it was lent the variable's copy of: the guard
    is on the element of a list, as it was before the change, and a loop
    over an array reads a copy of its own and has none.

  lent_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                 [--stride N] [--expect-element]

--stride N takes every Nth program. --expect-element is for a compiler
from before the change: the programs that read the element as it is by
then, or differ between the two builds, are counted and are not failures.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PIN = 'list changed while a pointer to one of its elements is in use'
# The bytes of a part that is lent are guarded where the element lies for
# the call (#2390): a callee that releases them itself is stopped.
GUARD = 'a part of a value that is in use was released'
N = 3

# A lock kept in an optional, in the payload of an enum or in a vector is
# never destroyed, with or without a loop (#1871), and a lock that is
# replaced by an assignment to its field is not either (#2317): these
# programs are run for memory errors and for what they print, and their
# lost memory is not counted until that is fixed. (A list of locks,
# `[Mutex[Int]]`, has no kind here: its C does not compile. Nor has an
# element of a tuple, which is no place: a tuple is taken apart.)
LOCK_NEVER_DESTROYED = ('optlock', 'slot', 'wslot', 'vault')
LOCK_ASSIGNED_LEAKS = ('mutex', 'rwlock')

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
'''


def name_len(i):
    return len(f'name number {i} long enough for the heap')


LOCKED = '''object Holder {
    var m: Mutex[Int]
    var note: String
    init(i: Int) {
        self.m = Mutex(i)
        self.note = name(i)
    }
}
'''
GATE = '''interface Gate {
    readonly func peek() -> Int
}
object Latch impl Gate {
    var m: Mutex[Int]
    var tag: String
    init(i: Int) {
        self.m = Mutex(i)
        self.tag = name(i)
    }
    readonly func peek() -> Int { return self.tag.upper().len() * 1000 + self.m.lock().get() }
}
'''
SLOT = '''enum Slot { Free, Held(Mutex[Int], String) }
func slotv(s: Slot) -> Int {
    match s {
        Slot.Held(lk, note) -> { return note.upper().len() * 1000 + lk.lock().get() }
        Slot.Free -> { return 0 }
    }
}
'''

# kind -> (declarations, element type, constructor of element `i`,
#          the part of the variable `x` that is lent, its type,
#          the body of `rd(p: <type>) -> Int`, the model of what it reads
#          for id i, the same read by a method called on the part (or
#          None), a statement that replaces the part of `{at}` with that of
#          id `{v}` (or None), what replacing the element does: 'new' the
#          variable goes on reading what it had, 'stop' the pin stops)
KINDS = {
    'mutex': (LOCKED, 'Holder', 'Holder({i})', 'x.m', 'Mutex[Int]',
              'val g = p.lock()\n    return g.get()', lambda i: i,
              'x.m.lock().get()', '{at}.m = Mutex({v})', 'new'),
    'rwlock': ('''object Holder {
    var l: RWLock[String]
    var n: Int
    init(i: Int) {
        self.l = RWLock(name(i))
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.l', 'RWLock[String]',
               'val g = p.read()\n    return g.get().upper().len()', name_len,
               'x.l.read().get().upper().len()', '{at}.l = RWLock(name({v}))', 'new'),
    'chan': ('''object Holder {
    var c: Channel[Int]
    var note: String
    init(i: Int) {
        self.c = Channel[Int](2)
        self.c.send(i)
        self.note = name(i)
    }
}
''', 'Holder', 'Holder({i})', 'x.c', 'Channel[Int]',
             'val v = p.recv()\n    p.send(v)\n    return v', lambda i: i,
             None, None, 'new'),
    'box': ('''object Sample { val a: Int }
object Holder {
    var b: Box[Sample]
    var note: String
    init(i: Int) {
        self.b = Box(Sample(i))
        self.note = name(i)
    }
}
''', 'Holder', 'Holder({i})', 'x.b', 'Box[Sample]',
            'return p.unwrap().a', lambda i: i,
            None, None, 'stop'),
    'token': ('''nocopy object Token {
    val id: Int
    readonly func num() -> Int { return self.id }
}
object Holder {
    var tok: Token
    var note: String
    init(i: Int) {
        self.tok = Token(i)
        self.note = name(i)
    }
}
''', 'Holder', 'Holder({i})', 'x.tok', 'Token',
              'return p.id', lambda i: i,
              'x.tok.num()', '{at}.tok = Token({v})', 'new'),
    # An element that owns nothing: no round keeps it, and none is needed.
    'plain': ('''nocopy object Token {
    val id: Int
    readonly func num() -> Int { return self.id }
}
object Holder {
    var tok: Token
    var n: Int
    init(i: Int) {
        self.tok = Token(i)
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.tok', 'Token',
              'return p.id', lambda i: i,
              'x.tok.num()', '{at}.tok = Token({v})', 'new'),
    'wplain': ('''nocopy object Token {
    val id: Int
    readonly func num() -> Int { return self.id }
}
''', 'Token', 'Token({i})', 'x', 'Token',
               'return p.id', lambda i: i,
               'x.num()', None, 'new'),
    'named': ('''nocopy object Named {
    var s: String
    var id: Int
    init(s: String, id: Int) {
        self.s = s
        self.id = id
    }
    readonly func num() -> Int { return self.s.upper().len() * 1000 + self.id }
}
object Holder {
    var who: Named
    var n: Int
    init(i: Int) {
        self.who = Named(name(i), i)
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.who', 'Named',
              'return p.s.upper().len() * 1000 + p.id', lambda i: name_len(i) * 1000 + i,
              'x.who.num()', '{at}.who = Named(name({v}), {v})', 'new'),
    'wtoken': ('''nocopy object Token {
    var s: String
    var id: Int
    init(s: String, id: Int) {
        self.s = s
        self.id = id
    }
    readonly func num() -> Int { return self.s.upper().len() * 1000 + self.id }
}
''', 'Token', 'Token(name({i}), {i})', 'x', 'Token',
               'return p.s.upper().len() * 1000 + p.id', lambda i: name_len(i) * 1000 + i,
               'x.num()', None, 'new'),
    'wholder': (LOCKED, 'Holder', 'Holder({i})', 'x', 'Holder',
                'val g = p.m.lock()\n    return p.note.upper().len() * 1000 + g.get()',
                lambda i: name_len(i) * 1000 + i,
                'x.note.upper().len() * 1000 + x.m.lock().get()', None, 'new'),
    'nested': (LOCKED + '''object Outer {
    var inner: Holder
    var n: Int
    init(i: Int) {
        self.inner = Holder(i)
        self.n = i
    }
}
''', 'Outer', 'Outer({i})', 'x.inner.m', 'Mutex[Int]',
               'val g = p.lock()\n    return g.get()', lambda i: i,
               'x.inner.m.lock().get()', '{at}.inner = Holder({v})', 'new'),
    'vault': ('''object Holder {
    var ms: [Mutex[Int]; 2]
    var note: String
    init(i: Int) {
        self.ms = [Mutex(i), Mutex(i)]
        self.note = name(i)
    }
}
''', 'Holder', 'Holder({i})', 'x.ms[1]', 'Mutex[Int]',
              'val g = p.lock()\n    return g.get()', lambda i: i,
              'x.ms[1].lock().get()', '{at}.ms[1] = Mutex({v})', 'new'),
    'optlock': ('''object Holder {
    var m: Mutex[Int]?
    var note: String
    init(i: Int) {
        self.m = Mutex(i)
        self.note = name(i)
    }
}
''', 'Holder', 'Holder({i})', 'x.m', 'Mutex[Int]?',
                'if p != null {\n        val g = p.lock()\n        return g.get()\n    }\n    return 0',
                lambda i: i,
                None, '{at}.m = Mutex({v})', 'new'),
    'gate': (GATE + '''object Holder {
    var gate: Gate
    var n: Int
    init(i: Int) {
        self.gate = Latch(i)
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.gate', 'Gate',
             'return p.peek()', lambda i: name_len(i) * 1000 + i,
             'x.gate.peek()', '{at}.gate = Latch({v})', 'new'),
    'wgate': (GATE, 'Gate', 'Latch({i})', 'x', 'Gate',
              'return p.peek()', lambda i: name_len(i) * 1000 + i,
              'x.peek()', None, 'new'),
    'slot': (SLOT + '''object Holder {
    var slot: Slot
    var n: Int
    init(i: Int) {
        self.slot = Slot.Held(Mutex(i), name(i))
        self.n = i
    }
}
''', 'Holder', 'Holder({i})', 'x.slot', 'Slot',
             'return slotv(p)', lambda i: name_len(i) * 1000 + i,
             None, '{at}.slot = Slot.Held(Mutex({v}), name({v}))', 'new'),
    'wslot': (SLOT, 'Slot', 'Slot.Held(Mutex({i}), name({i}))', 'x', 'Slot',
              'return slotv(p)', lambda i: name_len(i) * 1000 + i,
              None, None, 'new'),
}

CALLS = ('func', 'method', 'fnvalue', 'lambda', 'iface', 'late', 'capture', 'spawn')
OTHERS = ('none', 'direct', 'before', 'lent')
PLACES = ('self', 'global', 'handle', 'byvalue', 'view', 'fixed', 'bounded')
CHANGES = ('elem', 'part')


def program(kind, call, other, place, change):
    decls, ty, mk, part, pty, body, _, direct, part_stmt, _ = KINDS[kind]
    at = {'self': 'store.xs', 'global': 'glist', 'handle': 'store.inner.xs', 'byvalue': 'given',
          'view': 'store.xs', 'fixed': 'store.arr', 'bounded': 'store.bv'}[place] + '[i]'
    over = {'self': 'self.xs', 'global': 'glist', 'handle': 'self.inner.xs', 'byvalue': 'xs',
            'view': 'self.xs.view()', 'fixed': 'self.arr', 'bounded': 'self.bv'}[place]
    stmt = '{at} = ' + mk.replace('{i}', '{v}') if change == 'elem' else part_stmt
    stmt = stmt.format(at=at, v='(10 + i)')
    three = ', '.join(mk.format(i=i + 1) for i in range(N))
    lend = {'func': f'rd({part})', 'method': f'self.reader.read({part})', 'fnvalue': f'self.f({part})',
            'lambda': f'g({part})', 'iface': f'self.agent.read({part})',
            'late': f'rd_late({part}, i)',
            'capture': f'run_it(func() -> Int {{ return rd({part}) }})',
            'spawn': 'await h'}[call]
    hook = '' if call == 'late' else '            self.hook(i)\n'
    before = f'            println("direct {{{direct}}}")\n' if other == 'before' else ''
    if other == 'lent':
        before = f'            val q = rd({part})\n            println("first {{q}}")\n'
    if call == 'spawn':
        before += f'            val h = spawn("reader") {{ return rd({part}) }}\n'
    after = f'            println("direct {{{direct}}}")\n' if other == 'direct' else ''
    local = f'        val g = func(p: {pty}) -> Int {{ return rd(p) }}\n' if call == 'lambda' else ''
    return f'''{HEAD}{decls}func rd(p: {pty}) -> Int {{
    {body}
}}
interface Agent {{
    readonly func read(p: {pty}) -> Int
}}
object Clerk impl Agent {{
    var calls: Int
    init() {{ self.calls = 0 }}
    readonly func read(p: {pty}) -> Int {{ return rd(p) }}
}}
object Reader {{
    var calls: Int
    init() {{ self.calls = 0 }}
    readonly func read(p: {pty}) -> Int {{ return rd(p) }}
}}
object Inner {{
    var xs: [{ty}]
    init() {{ self.xs = [{three}] }}
}}
object Store {{
    var xs: [{ty}]
    var arr: [{ty}; {N}]
    var bv: [{ty}; <= {N + 1}]
    var inner: shared Inner
    var hook: func(Int) -> Void
    var f: func({pty}) -> Int
    var agent: Agent
    var reader: Reader
    init() {{
        self.xs = [{three}]
        self.arr = [{three}]
        self.bv = [{three}]
        self.inner = shared Inner()
        self.hook = func(i: Int) {{}}
        self.f = rd
        self.agent = Clerk()
        self.reader = Reader()
    }}
    func run({'xs: [' + ty + ']' if place == 'byvalue' else ''}) {{
        var i = 0
{local}        for x in {over} {{
{hook}{before}            val r = {lend}
            println("lent {{r}}")
{after}            i = i + 1
        }}
    }}
}}
var store = Store()
var glist: [{ty}] = [{three}]
var given: [{ty}] = [{three}]
func change(i: Int) {{
    {stmt}
}}
func run_it(f: func() -> Int) -> Int {{ return f() }}
func rd_late(p: {pty}, i: Int) -> Int {{
    change(i)
    return rd(p)
}}
func main() {{
    store.hook = change
    store.run({'given' if place == 'byvalue' else ''})
}}
'''


def cases():
    for kind in KINDS:
        for call in CALLS:
            for other in OTHERS:
                if other in ('direct', 'before') and KINDS[kind][7] is None:
                    continue
                for place in PLACES:
                    # (a list of interface values has no view)
                    if place == 'view' and kind == 'wgate':
                        continue
                    for change in CHANGES:
                        if change == 'part' and KINDS[kind][8] is None:
                            continue
                        yield kind, call, other, place, change


# What the guard of the call does not stop: an interface value is held by
# its place, and a lock that is assigned leaks the one it replaces (#2317),
# as does the element of a vector of locks and an optional one (#1871); a
# `nocopy` object and an enum are released where they are assigned only
# with the object they lie in. An element that owns nothing releases
# nothing: the callee reads the variable's bytes and nothing stops.
UNGUARDED_ELEM = ('gate', 'wgate', 'plain', 'wplain')
GUARDED_PART = ('nested', 'vault')


def expected(kind, call, other, place, change):
    """The lines the program prints, None where the pin stops it, GUARD
    where the guard of the call does."""
    model, effect = KINDS[kind][6], KINDS[kind][9]
    if effect == 'stop' and change == 'elem':
        return None
    if call == 'late' and place not in ('fixed', 'bounded'):
        if (change == 'elem' and kind not in UNGUARDED_ELEM) or (change == 'part' and kind in GUARDED_PART):
            return GUARD
    out = []
    for i in range(N):
        if other == 'before':
            out.append(f'direct {model(i + 1)}')
        if other == 'lent':
            out.append(f'first {model(i + 1)}')
        out.append(f'lent {model(i + 1)}')
        if other == 'direct':
            out.append(f'direct {model(i + 1)}')
    return out


def run_one(ironc, work, case, expect_element):
    tag = '_'.join(case)
    src = os.path.join(work, tag + '.iron')
    with open(src, 'w') as f:
        f.write(program(*case))
    p = subprocess.run([ironc, 'check', '--borrow-check=off', src], capture_output=True, text=True, timeout=300)
    if p.returncode != 0:
        return tag, 'fail', f'rejected:\n{p.stdout[-600:]}{p.stderr[-600:]}'
    exe = os.path.join(work, tag + '.bin')
    plain = os.path.join(work, tag + '.plain.bin')
    for out, skip in ((exe, None), (plain, 'all')):
        env = dict(os.environ)
        if skip:
            env['IRON_LIR_SKIP'] = skip
        p = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', out], capture_output=True, text=True,
                           timeout=600, cwd=work, env=env)
        if p.returncode != 0:
            return tag, 'fail', (f'does not build ({"no passes" if skip else "default"}):\n'
                                 f'{p.stdout[-600:]}{p.stderr[-600:]}')
    # (a task that reads a lock that was freed may never end)
    try:
        q = subprocess.run([plain], capture_output=True, text=True, timeout=120, cwd=work)
    except subprocess.TimeoutExpired:
        q = None
    os.remove(plain)
    leaks = ('none' if case[0] in LOCK_NEVER_DESTROYED or
             (case[4] == 'part' and case[0] in LOCK_ASSIGNED_LEAKS) else 'definite,indirect')
    try:
        p = subprocess.run(['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                            f'--errors-for-leak-kinds={leaks}', exe],
                           capture_output=True, text=True, timeout=600, cwd=work)
    except subprocess.TimeoutExpired:
        p = None
    os.remove(exe)
    if p is None or q is None:
        return tag, 'fail', f'does not end ({"default" if p is None else "no passes"})'
    want = expected(*case)
    if ('Invalid ' in p.stderr or p.returncode == 77 or
            ('definitely lost' in p.stderr and leaks != 'none')):
        return tag, 'fail', 'memory error:\n' + p.stderr[:900]
    bad = None
    if (p.returncode != 0) != (q.returncode != 0) or p.stdout != q.stdout:
        bad = (f'the unchecked build printed {p.stdout.splitlines()} (exit {p.returncode}), '
               f'the build without passes {q.stdout.splitlines()} (exit {q.returncode})')
    elif want is None or want == GUARD:
        if not (p.returncode in (134, -6) and (want or PIN) in p.stderr):
            bad = (f'expected the {"guard of the call" if want else "pin"} to stop it '
                   f'(exit {p.returncode}):\n{p.stdout[-300:]}{p.stderr[:600]}')
    elif p.returncode != 0:
        bad = f'exit {p.returncode}:\n{p.stderr[:900]}'
    elif p.stdout.split('\n')[:-1] != want:
        bad = f'printed {p.stdout.splitlines()} expected {want}'
    if bad is None:
        return tag, 'stop' if want is None else 'guard' if want == GUARD else 'ok', ''
    return (tag, 'element', bad) if expect_element else (tag, 'fail', bad)


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only, expect_element, listing = 4, 1, None, False, False
    i = 2
    while i < len(args):
        if args[i] == '-j':
            jobs = int(args[i + 1]); i += 2
        elif args[i] == '--stride':
            stride = int(args[i + 1]); i += 2
        elif args[i] == '--only':
            only = args[i + 1]; i += 2
        elif args[i] == '--expect-element':
            expect_element = True; i += 1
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
        print('for_lent_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    counts = {'ok': 0, 'stop': 0, 'guard': 0, 'element': 0, 'fail': 0}
    failed = []
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        for tag, status, detail in ex.map(lambda c: run_one(ironc, work, c, expect_element), todo):
            counts[status] += 1
            if status in ('fail', 'element'):
                failed.append((tag, status, detail))
    shown = failed if os.environ.get('LENT_MATRIX_ALL') else failed[:12]
    for tag, status, detail in shown:
        print(f'{status.upper()} {tag}: {detail}')
    summary = (f'{len(todo)} programs: {counts["ok"]} lend the part of the variable, '
               f'{counts["stop"]} stopped at the pin, {counts["guard"]} by the guard of the call')
    if expect_element:
        print(f'for_lent_matrix with a compiler from before the change: {summary}, '
              f'{counts["element"]} read the element as it is by then or differ between the builds, '
              f'{counts["fail"]} failed otherwise')
        return 0
    if counts['fail']:
        print(f'FAIL: for_lent_matrix: {counts["fail"]} of {summary}')
        return 1
    print(f'for_lent_matrix OK ({summary})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
