#!/usr/bin/env python3
"""The narrowed variable of a `for` loop over interface values, or a part
of it, lent to a call (#3027).

The round of a loop over a list of interface values keeps its variable
where the element is assigned. A method that changes the element where it
lies leaves the variable as it left the element (#2218, #2327), and the
round pins nothing for that. A value that owns only lists is pinned by the
call it is lent to; one with a part that is never copied (a
`StringBuilder`, a `nocopy` object) is lent where it lies and had no keep:
the callee took a view of its parameter, something it called made the
builder or the list grow, and a build without the checker read freed memory. The call
now keeps what the value owns, from when it is made to when it returns.
A part that is an interface value had no keep either; it is kept from
where it is written (`kid`, kid_program).

This writes one program for every combination of

  part    the implementor owns a StringBuilder (`sb`), a list beside one
          (`both`), a `nocopy` object that owns a list (`tok`)
  give    how it is lent: the binding of an arm of a type match (`arm`),
          the variable narrowed by `is` (`is`), the same given to a
          parameter of the interface (`iface`), the part alone (`armpart`,
          `ispart`), the receiver of a method (`recv`), of a method written
          with its type (`static`), an argument of a method (`method`),
          an argument of a function value (`fnvalue`)
  loop    over a global list (`global`), a list in a field (`field`), a
          list in the variable of an outer loop (`nested`)
  layout  the implementor lies in the interface value (`small`) or in the
          column of its type (`large`)
  when    the change is made by what the callee runs, between the view and
          its last read (`under`); by a later argument, before the callee
          takes its view (`later`); or by nothing (`none`)

and holds a build of each, under valgrind, to this: no memory error;
`under` stops at the pin of the part; `later` and `none` run to their end.
(`later` is not written for `iface`: the callee is given a copy of the
bytes made where the argument is written.) `check` accepts each or rejects
it with E0377 alone; the build waives that rule (--no-borrow-check).

The fixtures beside this script are held to the same in four builds:
`stops_*.iron` stop at a pin, `runs_*.iron` print their `.expected`, and
the C of `quiet_*.iron` pins no builder.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING]
            [--group sb|both|tok|kid|fixtures]

`--group` runs the programs of one part, or the fixtures alone: CTest
registers each as a test of its own.
"""
import argparse
import concurrent.futures
import glob
import itertools
import os
import re
import shutil
import subprocess
import sys

SB_PIN = 'StringBuilder changed while a for loop is reading the element it is in'
LIST_PIN = 'list changed while a pointer to one of its elements is in use'

# part: fields, init, growth, a view of it, its read, the part alone
PARTS = {
    'sb': ('var part: StringBuilder', 'self.part = StringBuilder()  self.part.push_str(name(s))',
           'for k in range(20) { self.part.push_str(name(n)) }', '{r}.part.bytes()', '{b.to_string().len() > 0}',
           'StringBuilder', '{r}.bytes()'),
    'both': ('var part: Tail', 'self.part = Tail(s)', 'self.part.add(n)', '{r}.part.ps.view()', '{b[0]}',
             'Tail', '{r}.ps.view()'),
    'tok': ('var part: Tok', 'self.part = Tok(s)', 'self.part.add(n)', '{r}.part.ps.view()', '{b[0]}',
            'Tok', '{r}.ps.view()'),
}
GIVES = ['arm', 'is', 'iface', 'armpart', 'ispart', 'recv', 'static', 'method', 'fnvalue']


def cells():
    for c in itertools.product(PARTS, GIVES, ['global', 'field', 'nested'], ['small', 'large'],
                               ['under', 'later', 'none']):
        if c[1] == 'iface' and c[4] == 'later':
            continue
        yield '_'.join(c), c


def program(part, give, loop, layout, when):
    fields, init, grow, view, read, part_t, part_view = PARTS[part]
    touch = '    touch(100)\n' if when == 'under' else ''
    last = 'grown(5)' if when == 'later' else '5'

    def body(v, ind='    '):
        return (f'{ind}val b = {v}\n' + (ind + touch.strip() + '\n' if touch else '') +
                f'{ind}return "{{a}} {read}"\n')

    pad = ''.join(f'    var a{i}: Int\n' for i in range(6)) if layout == 'large' else ''
    pad_init = ''.join(f'        self.a{i} = {i}\n' for i in range(6)) if layout == 'large' else ''
    src = f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
object Tail {{
    var ps: [Int]
    var sb: StringBuilder
    init(s: Int) {{
        self.ps = [s, s]
        self.sb = StringBuilder()
    }}
    func add(n: Int) {{ for k in range(40) {{ self.ps.push(k) }} }}
}}
nocopy object Tok {{
    var ps: [Int]
    init(s: Int) {{ self.ps = [s, s] }}
    func add(n: Int) {{ for k in range(40) {{ self.ps.push(k) }} }}
    drop {{ }}
}}
interface Shape {{
    func retag(n: Int)
}}
object Dot impl Shape {{
    {fields}
{pad}    init(s: Int) {{
        {init}
{pad_init}    }}
    func retag(n: Int) {{ {grow} }}
    readonly func show(a: Int) -> String {{
{body(view.format(r='self'), '        ')}    }}
}}
object Slab impl Shape {{
    var n: Int
    init(s: Int) {{ self.n = s }}
    func retag(n: Int) {{ self.n = n }}
}}
object User {{
    val k: Int
    readonly func use(d: Dot, a: Int) -> String {{
{body(view.format(r='d'), '        ')}    }}
}}
'''
    if loop == 'global':
        src += '''var xs: [Shape] = [Dot(1), Slab(2)]
func touch(n: Int) { for i in range(xs.len()) { xs[i].retag(n) } }
'''
        rounds, over = '    for x in xs {\n', 1
    else:
        src += '''object Holder {
    var items: [Shape]
    init() { self.items = [Dot(1), Slab(2)] }
    func bump(n: Int) { for i in range(self.items.len()) { self.items[i].retag(n) } }
}
var hs: [Holder] = [Holder(), Holder()]
func touch(n: Int) { for i in range(hs.len()) { hs[i].bump(n) } }
'''
        rounds, over = ('    for x in hs[0].items {\n', 1) if loop == 'field' else \
                       ('    for h in hs {\n    for x in h.items {\n', 2)
    src += f'''func grown(n: Int) -> Int {{
    touch(100)
    return n
}}
func use(d: Dot, a: Int) -> String {{
{body(view.format(r='d'))}}}
func usepart(p: {part_t}, a: Int) -> String {{
{body(part_view.format(r='p'))}}}
func useiface(s: Shape, a: Int) -> String {{
    if s is Dot {{
{body(view.format(r='s'), '        ')}    }}
    return ""
}}
'''
    call = {'arm': f'use(d, {last})', 'is': f'use(x, {last})', 'iface': f'useiface(x, {last})',
            'armpart': f'usepart(d.part, {last})', 'ispart': f'usepart(x.part, {last})',
            'recv': f'd.show({last})', 'static': f'Dot.show(d, {last})', 'method': f'u.use(d, {last})',
            'fnvalue': f'f(d, {last})'}[give]
    if give in ('is', 'iface', 'ispart'):
        inner = f'        if x is Dot {{ println({call}) }}\n'
    else:
        inner = f'        match x {{\n            Dot(d) -> {{ println({call}) }}\n            Slab(s) -> {{}}\n        }}\n'
    src += 'func main() {\n    val u = User(1)\n    val f = use\n' + rounds + inner + '    }\n' * over
    return src + '    println("end")\n}\n'


# implementor: owns a list (stops at the pin) or a String (its text is kept)
KID_OWNS = {'list': True, 'text': False}


def kid_cells():
    for c in itertools.product(KID_OWNS, ['small', 'large'], ['grown', 'replaced'], ['plain', 'optional'],
                               ['arm', 'is'], ['under', 'later', 'none']):
        if c[2] == 'grown' and c[3] == 'optional':
            continue
        yield 'kid_' + '_'.join(c), ('kid', *c)


def kid_program(owns, layout, change, optional, narrow, when):
    """A part of the variable that is an interface value, lent to a function
    that views what the value in it owns."""
    lst = KID_OWNS[owns]
    pad = ''.join(f'    var a{i}: Int\n' for i in range(8)) if layout == 'large' else ''
    pad_init = ''.join(f'        self.a{i} = {i}\n' for i in range(8)) if layout == 'large' else ''
    field, init, grow, view, read = (
        ('var own: [Int]', '[s, s]', 'for k in range(60) { self.own.push(k) }', 'view()', '{b[0]}') if lst else
        ('var own: String', 'name(s)', 'self.own = name(9)', 'bytes()', '{b.to_string()}'))
    q = '?' if optional == 'optional' else ''
    retag = {'grown': 'self.part.up()', 'replaced': 'self.part = ' + ('null' if q else 'Nut(5)')}[change]
    var, last = ('d' if narrow == 'arm' else 'x'), ('grown(5)' if when == 'later' else '5')
    call = f'println(use({var}.part, {last}))'
    round_ = f'match x {{ Dot(d) -> {{ {call} }} Slab(s) -> {{}} }}' if narrow == 'arm' else f'if x is Dot {{ {call} }}'
    return f'''func name(i: Int) -> String {{ return "name number {{i}} long enough for the heap" }}
interface Kid {{ func up() }}
object Leaf impl Kid {{
{pad}    {field}
    init(s: Int) {{
{pad_init}        self.own = {init}
    }}
    func up() {{ {grow} }}
}}
object Nut impl Kid {{
    var z: Int
    init(s: Int) {{ self.z = s }}
    func up() {{ self.z = 0 }}
}}
interface Shape {{ func retag() }}
object Dot impl Shape {{
    var part: Kid{q}
    init(s: Int) {{ self.part = Leaf(s) }}
    func retag() {{ {retag} }}
}}
object Slab impl Shape {{
    var n: Int
    init(s: Int) {{ self.n = s }}
    func retag() {{ self.n = 0 }}
}}
var xs: [Shape] = [Dot(1), Slab(2)]
func touch() {{ for i in range(xs.len()) {{ xs[i].retag() }} }}
func grown(n: Int) -> Int {{
    touch()
    return n
}}
func read(k: Kid, a: Int) -> String {{
    if k is Leaf {{
        val b = k.own.{view}
{"        touch()" if when == "under" else ""}
        return "{{a}} {read}"
    }}
    return "none"
}}
func use(k: Kid{q}, a: Int) -> String {{
    {"if k == null { return 'null' }".replace("'", '"') if q else ""}
    return read(k, a)
}}
func main() {{
    for x in xs {{
        {round_}
    }}
    println("end")
}}
'''


def sh(cmd, cwd=None, timeout=300):
    return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          errors='replace', timeout=timeout)


def checked(ironc, path):
    r = sh([ironc, 'check', '--borrow-check=off', path])
    codes = set(re.findall(r'error\[(E\d+)\]', r.stdout + r.stderr))
    if r.returncode != 0 and codes != {'E0377'}:
        return f'rejected, not by E0377 alone: {sorted(codes)}'
    return None


def ran(ironc, work, path, stem, flags, stop, expected):
    """Build `path` and run it under valgrind; the problem, or None."""
    exe = os.path.join(work, stem + '.bin')
    r = sh([ironc, 'build', '--no-borrow-check', *flags, path, '-o', exe], cwd=work)
    if r.returncode != 0:
        return 'does not build: ' + (r.stdout + r.stderr)[-600:]
    try:
        r = sh(['valgrind', '-q', '--error-exitcode=77', exe], cwd=work)
    finally:
        os.remove(exe)
    if r.returncode == 77 or re.search(r'Invalid (read|write|free)|uninitialised', r.stderr):
        return 'memory error: ' + r.stderr[:600]
    if stop:
        if r.returncode == 0:
            return f'ran to its end, expected the stop "{stop[0]}"'
        if not any(s in r.stderr for s in stop):
            return f'stopped, not by the pin: {r.stderr[:300]}'
        return None
    if r.returncode != 0:
        return f'exit {r.returncode}: {r.stderr[:300]}'
    if expected is not None and r.stdout != expected:
        return f'printed {r.stdout!r}, expected {expected!r}'
    return None


def kid_stops(c):
    return KID_OWNS[c[1]] and c[6] != 'none'


def run_cell(ironc, work, name, c):
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(kid_program(*c[1:]) if c[0] == 'kid' else program(*c))
    if c[0] == 'kid':
        # An interface value is given as the bytes read where it is
        # written: what it owns is kept from there on.
        problem = checked(ironc, path)
        if problem:
            return name, problem
        stop = [LIST_PIN] if kid_stops(c) else None
        own = '1' if KID_OWNS[c[1]] else 'name number 1 long enough for the heap'
        return name, ran(ironc, work, path, name, [], stop, None if stop else f'5 {own}\nend\n')
    part, _, loop, _, when = c
    problem = checked(ironc, path)
    if problem:
        return name, problem
    stop = None
    if when == 'under':
        stop = [SB_PIN] if part == 'sb' else [LIST_PIN]
    line = '5 true\n' if part == 'sb' else '5 1\n'
    expected = line * (2 if loop == 'nested' else 1) + 'end\n'
    return name, ran(ironc, work, path, name, [], stop, None if stop else expected)


def run_fixture(ironc, work, path, flavor):
    stem = os.path.basename(path)[:-5]
    name = f'{stem} ({flavor or "default"})'
    problem = checked(ironc, path)
    if problem:
        return name, problem
    kind = stem.split('_')[0]
    expected = None
    if kind != 'stops':
        with open(path[:-5] + '.expected') as f:
            expected = f.read()
    problem = ran(ironc, work, path, stem + flavor, [flavor] if flavor else [],
                  [SB_PIN, LIST_PIN] if kind == 'stops' else None, expected)
    if problem is None and kind == 'quiet' and not flavor:
        copy = os.path.join(work, stem + '.iron')
        shutil.copy(path, copy)
        r = sh([ironc, 'build', '--borrow-check=off', '--emit-c', copy], cwd=work)
        c = os.path.join(work, '.iron-build', stem + '.c')
        if r.returncode != 0 or not os.path.exists(c):
            return name, 'no C written'
        with open(c, errors='replace') as f:
            if 'iron_list_iter_pin((const void *)(uintptr_t)' in f.read():
                return name, 'a call that changes nothing pins the builder'
    return name, problem


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('workdir')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--only')
    ap.add_argument('--group', choices=[*PARTS, 'kid', 'fixtures'])
    args = ap.parse_args()
    todo = [(n, c) for n, c in [*cells(), *kid_cells()]
            if (not args.only or args.only in n) and (not args.group or args.group == c[0])]
    here = os.path.dirname(os.path.abspath(__file__))
    fixtures = [(f, fl) for f in sorted(glob.glob(os.path.join(here, '*.iron')))
                for fl in ('', '--release', '--debug', '--no-optimize')
                if (not args.only or args.only in os.path.basename(f)) and args.group in (None, 'fixtures')]
    if args.list:
        print('\n'.join(n for n, _ in todo))
        return 0
    if not shutil.which('valgrind'):
        print('for_round_iface_lent_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(args.workdir, exist_ok=True)
    work = os.path.abspath(args.workdir)
    ironc = os.path.abspath(args.ironc)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(args.j, 1)) as pool:
        jobs = [pool.submit(run_cell, ironc, work, n, c) for n, c in todo]
        jobs += [pool.submit(run_fixture, ironc, work, f, fl) for f, fl in fixtures]
        for j in jobs:
            name, problem = j.result()
            if problem:
                failed += 1
                print(f'FAIL {name}: {problem}')
    if failed:
        print(f'for_round_iface_lent_matrix FAILED ({failed} of {len(jobs)})')
        return 1
    if not args.only and args.group in (None, 'fixtures') and len(fixtures) < 9 * 4:
        print(f'for_round_iface_lent_matrix FAILED (only {len(fixtures)} fixture runs)')
        return 1
    stops = sum(1 for _, c in todo if (kid_stops(c) if c[0] == 'kid' else c[4] == 'under'))
    print(f'for_round_iface_lent_matrix OK ({len(todo)} programs: {stops} stop at the pin, {len(todo) - stops} '
          f'run to their end; {len(fixtures)} runs of the fixtures; none makes a memory error)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
