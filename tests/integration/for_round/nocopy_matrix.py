#!/usr/bin/env python3
"""A `for` variable never shows an object declared `nocopy` behind an
interface value as it was before a change in place (#2925).

The variable of `for x in xs` is a copy of the bytes of the element. An
implementor that is or holds an object declared `nocopy` cannot be copied:
there is one of it, and a second set of its bytes that goes on being read
after a method changed the object where the element keeps it tells the
program that a closed connection is open. Before #2891 a loop over an
array of fixed size or a bounded vector, which reads a copy of the whole
array, and a loop over a list of objects that hold the interface value
did exactly that: no memory error, exit 0, the old text.

This writes one program for every combination that makes sense of

  kind    how the interface value lies in the element: the element itself
          (`iface`), the element behind another interface (`frame`), a
          field (`field`), a field of a field (`nested`), an optional
          field (`opt`), an element of a fixed array in a field (`vec`),
          a field reached only through methods of the holder (`meth`),
          an optional element (`optel`), an element of a growable list in
          a field (`listin`)
  cont    what is looped over: a growable list, an array of fixed size, a
          bounded vector
  loc     where it is: a field of a global, a field of `self`, a field of
          an object behind a `shared` handle, a `var` parameter
  layout  `only`: the implementor with the `nocopy` object is small and
          the only one constructed; `wideonly`: large and the only one
          (both inline); `small`: small, beside another implementor;
          `wide`: large beside another (behind a pointer)
  drop    whether the `nocopy` object has a `drop` block
  change  who closes the connection: a statement of the round that names
          the element, a function, a function with a `var` parameter that
          is given the element
  read    how the round reads its variable after the change: a method of
          the value, a function that takes the variable by value, the
          binding of a type match on it (the change is made in the arm),
          or a function that is given the variable and runs the change
          before it reads (`under`)
  target  the element of the round under way (`own`) or of the next round

Every read prints what the variable shows beside what the element shows
where it lies at that moment, so a program checks itself: a line whose two
halves differ is the fault of the issue. The model, in every layout:

  - a loop over an array of fixed size or a bounded vector stops with "an
    object that is in use was changed" where an element the loop has
    still to finish reading is changed (#2891);
  - a loop over a list whose elements hold the interface value stops the
    same way where the element of the round under way is changed, and
    runs where the element of another round is;
  - a loop over a list of interface values reads what the method left
    (#2218, #2327), and stops where the change runs under a function that
    was lent the variable (#2391);
  - an interface value in a growable list in the element is read where
    the list keeps it, which is never a copy; changing it under a function
    that was lent the variable stops with "a value that is in use was
    changed" (#2876): the function reads the other fields of the element
    as they were.

The three programs of the issue are run as they were written there.

  nocopy_matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
                   [--stride N] [--valgrind] [--expect-stale]

--stride N takes every Nth program. --valgrind runs each program under
valgrind (no invalid read or write; leaks are not counted: a program that
stops frees nothing). --expect-stale is for a compiler from before #2891:
the programs that show the object as it was are counted and are not
failures.
"""
import itertools
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STOP = 'an object that is in use was changed'
WRITTEN = 'a value that is in use was changed'
PIN = 'list changed while a pointer to one of its elements is in use'
PAD = [f'p{i}' for i in range(12)]


def decls(layout, drop):
    wide = layout in ('wideonly', 'wide')
    spare = layout in ('small', 'wide')
    padf = ''.join(f'    var {c}: Int\n' for c in PAD) if wide else ''
    padi = ''.join(f'        self.{c} = 0\n' for c in PAD) if wide else ''
    d = '    drop { drops = drops + 1 }\n' if drop else ''
    return f'''var drops: Int = 0
nocopy object Conn {{
    var name: String
    init(i: Int) {{ self.name = "connection number {{i}} long enough for the heap" }}
    func shut() {{ self.name = "closed {{self.name}}" }}
{d}}}
interface Link {{
    readonly func state() -> String
    func close()
}}
object Tcp impl Link {{
    var c: Conn
{padf}    init(i: Int) {{
        self.c = Conn(i)
{padi}    }}
    readonly func state() -> String {{ return self.c.name }}
    func close() {{ self.c.shut() }}
}}
object Udp impl Link {{
    var n: Int
    init(i: Int) {{ self.n = i }}
    readonly func state() -> String {{ return "udp" }}
    func close() {{ self.n = 0 }}
}}
func oshut(var l: Link?) {{
    if l != null {{ l.close() }}
}}
func ost(l: Link?) -> String {{
    if l != null {{ return l.state() }}
    return "none"
}}
{"var spare: Link = Udp(7)" + chr(10) if spare else ""}'''


H = '''object H {
    var l: Link
    var n: Int
    init(i: Int) {
        self.l = Tcp(i)
        self.n = i
    }
}
'''
# kind -> (declarations, element type, constructor of the element with id
#          {i}, read of the value in {x}, change of the element {at},
#          the interface value in the variable for a type match or None)
KINDS = {
    'iface': ('', 'Link', 'Tcp({i})', '{x}.state()', '{at}.close()', 'x'),
    'frame': ('''interface Wrap {
    readonly func st() -> String
    func shut()
}
object Frame impl Wrap {
    var inner: Link
    var p: Int
    init(i: Int) {
        self.inner = Tcp(i)
        self.p = 0
    }
    readonly func st() -> String { return self.inner.state() }
    func shut() { self.inner.close() }
}
object Bare impl Wrap {
    var p: Int
    init(i: Int) { self.p = i }
    readonly func st() -> String { return "bare" }
    func shut() { self.p = 0 }
}
var wspare: Wrap = Bare(1)
''', 'Wrap', 'Frame({i})', '{x}.st()', '{at}.shut()', None),
    'field': (H, 'H', 'H({i})', '{x}.l.state()', '{at}.l.close()', 'x.l'),
    'nested': (H + '''object O {
    var h: H
    var note: String
    init(i: Int) {
        self.h = H(i)
        self.note = "note {i}"
    }
}
''', 'O', 'O({i})', '{x}.h.l.state()', '{at}.h.l.close()', 'x.h.l'),
    'opt': ('''object H {
    var l: Link?
    var n: Int
    init(i: Int) {
        self.l = Tcp(i)
        self.n = i
    }
    func shut() {
        if self.l != null { self.l.close() }
    }
}
''', 'H', 'H({i})', 'ost({x}.l)', '{at}.shut()', None),
    'vec': ('''object H {
    var ls: [Link; 2]
    var n: Int
    init(i: Int) {
        self.ls = [Tcp(i), Tcp(i)]
        self.n = i
    }
}
''', 'H', 'H({i})', '{x}.ls[1].state()', '{at}.ls[1].close()', 'x.ls[1]'),
    'meth': ('''object H {
    var l: Link
    var n: Int
    init(i: Int) {
        self.l = Tcp(i)
        self.n = i
    }
    func shut() { self.l.close() }
    readonly func st() -> String { return self.l.state() }
}
''', 'H', 'H({i})', '{x}.st()', '{at}.shut()', 'x.l'),
    'optel': ('', 'Link?', 'Tcp({i})', 'ost({x})', 'oshut({at})', None),
    'listin': ('''object H {
    var ls: [Link]
    var n: Int
    init(i: Int) {
        self.ls = [Tcp(i), Tcp(i)]
        self.n = i
    }
}
''', 'H', 'H({i})', '{x}.ls[1].state()', '{at}.ls[1].close()', None),
}
CONTS = ('list', 'array', 'bvec')
LOCS = ('global', 'self', 'shared', 'param')
LAYOUTS = ('only', 'wideonly', 'small', 'wide')
DROPS = ('plain', 'drop')
CHANGES = ('direct', 'func', 'varparam')
READS = ('method', 'call', 'match', 'under')
TARGETS = ('own', 'next')


def program(kind, cont, loc, layout, drop, change, read, target):
    kd, ty, mk, rd, ch, link = KINDS[kind]
    cty = {'list': f'[{ty}]', 'array': f'[{ty}; 2]', 'bvec': f'[{ty}; <= 4]'}[cont]
    els = ', '.join(mk.format(i=i + 1) for i in range(2))
    me = {'self': 'self.xs', 'shared': 'g.inner.xs', 'param': 'xs'}.get(loc, 'g.xs')
    there = 'g.inner.xs' if loc == 'shared' else 'g.xs'
    t = 'i' if target == 'own' else '(i + 1) % 2'
    chs = {'direct': ch.format(at=f'{me}[t]'), 'func': 'chg(t)', 'varparam': f'shut({me}[t])'}[change]
    truth = rd.format(x=f'{me}[i]')
    body = f'            val t = {t}\n'
    if read == 'under':
        body += '            use(x, func() { chg(t) })\n'
        body += f'            println("R {{last}} T {{{truth}}}")\n'
    elif read != 'match':
        body += f'            {chs}\n'
    if read == 'match':
        body += f'''            match {link} {{
                Tcp(b) -> {{
                    {chs}
                    println("R {{b.state()}} T {{{truth}}}")
                }}
                Udp(u) -> {{}}
            }}
'''
    elif read == 'call':
        body += f'            println("R {{rd(x)}} T {{rd({me}[i])}}")\n'
    else:
        body += f'            println("R {{{rd.format(x="x")}}} T {{{truth}}}")\n'
    loop = f'''        var i = 0
        for x in {me} {{
{body}            i = i + 1
        }}
'''
    run = {'self': '        g.run()\n', 'param': '        runp(g.xs)\n'}.get(loc, loop)
    return f'''{decls(layout, drop == 'drop')}{kd}object Inner {{
    var xs: {cty}
    init() {{ self.xs = [{els}] }}
}}
object G {{
    var xs: {cty}
    var inner: shared Inner
    init() {{
        self.xs = [{els}]
        self.inner = shared Inner()
    }}
    func run() {{
{loop if loc == 'self' else ''}    }}
}}
var g = G()
var last: String = ""
func chg(t: Int) {{ {ch.format(at=f'{there}[t]')} }}
func shut(var e: {ty}) {{ {ch.format(at='e')} }}
func rd(p: {ty}) -> String {{ return {rd.format(x='p')} }}
func use(p: {ty}, f: func() -> Void) {{
    f()
    last = {rd.format(x='p')}
}}
{f"func runp(var xs: {cty}) {{{chr(10)}{loop}}}{chr(10)}" if loc == 'param' else ''}func main() {{
    if true {{
{run}    }}
    println("end")
}}
'''


def expected(kind, cont, loc, layout, drop, change, read, target):
    """'ok', 'stop' or 'written'."""
    if kind == 'listin':
        return 'written' if (read, target) == ('under', 'own') else 'ok'
    if cont != 'list':
        return 'stop'
    if target == 'next':
        return 'ok'
    if kind in ('iface', 'frame'):
        return 'stop' if read == 'under' else 'ok'
    return 'stop'


def combos():
    for c in itertools.product(KINDS, CONTS, LOCS, LAYOUTS, DROPS, CHANGES, READS, TARGETS):
        kind, cont, loc, layout, drop, change, read, target = c
        if read == 'under' and change != 'func':
            continue        # the change is the function value the callee runs
        if read == 'match' and KINDS[kind][5] is None:
            continue
        # A list of optional interface values in a field with an
        # implementor behind a pointer does not build (#2773).
        if kind == 'optel' and layout == 'wide':
            continue
        yield c


# The programs of the issue, as written there: each stops, and prints no
# line that shows a connection as it was after `close()`.
ISSUE_HEAD = '''nocopy object Conn {
    var name: String
    init(i: Int) { self.name = "connection number {i} long enough for the heap" }
    drop { println("drop <{self.name}>") }
}
interface Link {
    readonly func state() -> String
    func close()
}
object Tcp impl Link {
    var c: Conn
    init(i: Int) { self.c = Conn(i) }
    readonly func state() -> String { return self.c.name }
    func close() { self.c.name = "closed {self.c.name}" }
}
'''
ISSUE = {
    'issue_fixed_array_lent': ISSUE_HEAD + '''object HA { var a: [Link; 2]
    init(i: Int) { self.a = [Tcp(i), Tcp(i + 1)] }
}
var g: HA = HA(1)
func use(l: Link, f: func() -> Void) -> String { f()  val s = l.state()  println("in {s}")  return s }
func main() {
    for x in g.a { println("callee {use(x, func() { g.a[0].close()  g.a[1].close() })}") }
    println("after {g.a[0].state()} {g.a[1].state()}")
    println("end")
}
''',
    'issue_list_of_holders': ISSUE_HEAD + '''object H { var l: Link
    init(i: Int) { self.l = Tcp(i) }
}
func rd(p: H) -> String { return p.l.state() }
var gl: [H] = []
func chg() { gl[0].l.close() }
func main() {
    gl.push(H(1))  gl.push(H(2))
    for x in gl { chg()  println("in {rd(x)}") }
    println("after {rd(gl[0])}")
    println("end")
}
''',
    'issue_fixed_array_read': ISSUE_HEAD + '''var arr: [Link; 2] = [Tcp(1), Tcp(2)]
func main() {
    var k = 0
    for a in arr { arr[k].close()  println("round {a.state()}")  k = k + 1 }
    println("end")
}
''',
}


def classify(out, err, rc):
    """('stale' | 'stop' | 'written' | 'pin' | 'ok' | 'other', note)."""
    for line in out.splitlines():
        if line.startswith('R ') and ' T ' in line:
            shown, there = line[2:].split(' T ', 1)
            if shown != there:
                return 'stale', line
        # the programs of the issue
        if line.startswith(('in connection', 'round connection', 'callee connection')):
            return 'stale', line
    if STOP in err:
        return 'stop', ''
    if WRITTEN in err:
        return 'written', ''
    if PIN in err:
        return 'pin', ''
    if rc == 0 and out.rstrip().endswith('end'):
        return 'ok', ''
    return 'other', f'exit {rc}: {(err or out)[-200:]}'


def run_one(ironc, work, name, source, want, valgrind, classify=classify):
    src = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(source)
    try:
        b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], capture_output=True, text=True, timeout=600)
    except subprocess.TimeoutExpired:
        return name, 'fail', 'build timed out'
    if b.returncode != 0:
        return name, 'fail', 'does not build: ' + (b.stderr + b.stdout)[:300]
    cmd = [exe]
    if valgrind:
        cmd = ['valgrind', '-q', '--error-exitcode=97', '--leak-check=no', exe]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        return name, 'fail', 'run timed out'
    finally:
        if os.path.exists(exe):
            os.remove(exe)
    if valgrind and (r.returncode == 97 or 'Invalid read' in r.stderr or 'Invalid write' in r.stderr):
        return name, 'fail', 'memory error: ' + r.stderr[:300]
    got, note = classify(r.stdout, r.stderr, r.returncode)
    if got == 'stale':
        return name, 'stale', note
    if got != want:
        return name, 'fail', f'expected {want}, got {got} {note}'
    return name, 'ok', ''


def main():
    args = sys.argv[1:]
    if len(args) < 2:
        print(__doc__)
        return 2
    ironc, work = args[0], args[1]
    jobs, stride, only = 4, 1, ''
    if '-j' in args:
        jobs = int(args[args.index('-j') + 1])
    if '--stride' in args:
        stride = int(args[args.index('--stride') + 1])
    if '--only' in args:
        only = args[args.index('--only') + 1]
    valgrind = '--valgrind' in args
    expect_stale = '--expect-stale' in args
    cases = [('_'.join(c), program(*c), expected(*c)) for c in combos()]
    cases = cases[::stride]
    cases += [(name, source, 'stop') for name, source in ISSUE.items()]
    cases = [c for c in cases if only in c[0]]
    if '--list' in args:
        for name, _, want in cases:
            print(name, want)
        print(f'{len(cases)} programs')
        return 0
    if valgrind and not shutil.which('valgrind'):
        print('for_round_nocopy_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    failed, stale = [], []
    with ThreadPoolExecutor(jobs) as ex:
        for name, verdict, note in ex.map(lambda c: run_one(ironc, work, c[0], c[1], c[2], valgrind), cases):
            if verdict == 'stale':
                stale.append((name, note))
            elif verdict == 'fail':
                failed.append((name, note))
    for name, note in failed[:40]:
        print(f'FAIL {name}: {note}')
    if not expect_stale:
        for name, note in stale[:40]:
            print(f'STALE {name}: {note}')
    print(f'{len(cases)} programs, {len(stale)} show the object as it was, {len(failed)} other failures')
    if failed or (stale and not expect_stale):
        print('for_round_nocopy_matrix FAILED')
        return 1
    print('for_round_nocopy_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
