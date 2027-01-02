#!/usr/bin/env python3
"""A callee that assigns a place of interface type changes what lies in the
value it held (#2609, #2126).

A field of interface type is narrowed with `is`, and a list, an array of
fixed size, a bounded vector or a String of the implementor is looped over
or a view of it is taken. Code the function calls gives the field another
implementor. The rule of the loop and the rule of the view (E0377) did not
count that assignment as a change of anything under the field: a loop
stopped at run time, and a view read the list the interface value had
released, or the bytes of the other implementor as elements.

This writes one program for every

  kind    what is under the interface value: ints (a list of numbers), objs
          (a list of objects), nested (a list in an object field of the
          implementor), fixed and fixed_objs (an array of fixed size),
          bounded and bounded_objs (a bounded vector), text (a String)
  hold    loop (`for x in self.shape.xs`), view_val (a view bound to a
          `val` and read after the change), view_lent (a view given to a
          function that makes the change and then reads it)
  change  how the interface value is replaced: direct (a statement of the
          function), method (a method of the holder), global (a function
          that names the holder as a global), fvalue (a function given as a
          value), lambda, local (a narrowed local given to a `var`
          parameter of the interface type), iface_param (the field given
          to such a parameter), nested_holder (the holder is a field),
          iface_routed (a method called through another interface),
          optional (the field is optional and set to null),
          holder_replaced (the object that holds the field is replaced),
          list_elem (the interface value is an element of a list)

and, beside each, the same program with the change left out (its
reference). For every program:

  - the verdict of `ironc check` in the three modes, and what the program
    does when it is built with --no-borrow-check (clean, stop: a run-time
    check stops it, invalid: valgrind reports an error, wrong: it prints
    something else than its reference), are the line of the program in
    iface_field_assign_matrix.expected;
  - a program that is accepted with the checker on runs clean and prints
    what its reference prints, unless KNOWN names why it stops;
  - a program whose view is accepted by the unchecked mode does the same;
    the ones it rejects stop at the pin of the view when a function value, a
    lambda or a method called through an interface makes the change, and most
    others read freed memory or a wrong value;
  - the reference is accepted in the three modes.

The programs in iface_field_assign/ are those of the issues, and two where
the loop or the view is in a method of the implementor that is called
through the interface value while a function it calls replaces that value
(the unchecked build stops there: "an interface value was replaced while one
of its methods is running"): each is
rejected (the `-- expect:` line: E0377 with the checker on, or on every
build) and fails when it is built without the rule as its `-- without the
rule` line says; near_misses.iron is
accepted in the three modes and prints near_misses.expected under
valgrind.

Usage: iface_field_assign_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--no-valgrind] [--write] [--expect-broken]
--write: write the expected table from what this compiler does.
--expect-broken: for a compiler without the fix; counts the programs that
fail and fails if none does.
"""
import argparse
import concurrent.futures
import itertools
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
EXPECTED = os.path.join(HERE, 'iface_field_assign_matrix.expected')
FIXED = os.path.join(HERE, 'iface_field_assign')
MODES = (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict'])
HOLDS = ('loop', 'view_val', 'view_lent')
CHANGES = ('direct', 'method', 'global', 'fvalue', 'lambda', 'local', 'iface_param',
           'nested_holder', 'iface_routed', 'optional', 'holder_replaced', 'list_elem')

# Programs that are accepted with the checker on and stop at run time, and
# why. Nothing here reads freed memory or prints a wrong result.
KNOWN = {
    # A change made by a method called through an interface, under a loop
    # whose list the method reaches by a global: the loop is not compared
    # with it (the same without any interface value on the way to the
    # list), and the pin of the loop stops the program: manual 6.9.7.
    'ints__loop__iface_routed': 'the list itself is left to the pin of the loop',
    'objs__loop__iface_routed': 'the list itself is left to the pin of the loop',
    'nested__loop__iface_routed': 'the list itself is left to the pin of the loop',
    # A narrowed local given to a `var` parameter of the interface type
    # whose callee stores another implementor: the run-time check of the
    # call (#1101) stops the program. The loop over an array of numbers
    # reads its own copy, so the rule of the loop has nothing to hold.
    'fixed__loop__local': 'the run-time check of a narrowed binding given by reference',
    'bounded__loop__local': 'the run-time check of a narrowed binding given by reference',
}

KINDS = {
 # name: (field decl in Circle, init, path from the shape, element use)
 'ints':   ('var xs: [Int]', 'self.xs = [1, 2, 3]', 'xs', 'println("{x}")', 'Int'),
 'objs':   ('var xs: [P]', 'self.xs = [P(1), P(2)]', 'xs', 'println(x.name.upper())', 'P'),
 'nested': ('var e: El', 'self.e = El(5)', 'e.xs', 'println("{x}")', 'Int'),
 'fixed':  ('var xs: [Int; 3]', 'self.xs = [1, 2, 3]', 'xs', 'println("{x}")', 'Int'),
 'fixed_objs': ('var xs: [P; 2]', 'self.xs = [P(1), P(2)]', 'xs', 'println(x.name.upper())', 'P'),
 'bounded': ('var xs: [Int; <=4]', 'self.xs = [1, 2, 3]', 'xs', 'println("{x}")', 'Int'),
 'bounded_objs': ('var xs: [P; <=4]', 'self.xs = [P(1), P(2)]', 'xs', 'println(x.name.upper())', 'P'),
 'text': ('var xs: String', 'self.xs = name(7)', 'xs', 'println("{x}")', 'UInt8'),
}
PRE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object P {
    var name: String
    init(i: Int) { self.name = name(i) }
}
object El {
    var n: Int
    var xs: [Int]
    init(k: Int) { self.n = k  self.xs = [k, k, k] }
}
interface Shape { readonly func area() -> Int }
object Circle impl Shape {
    %(decl)s
    init() { %(init)s }
    readonly func area() -> Int { return 1 }
}
object Sq impl Shape {
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    init() { self.a = 6666  self.b = 6666  self.c = 6666  self.d = 6666  self.e = 6666  self.f = 6666 }
    readonly func area() -> Int { return self.a }
}
func use_view(v: View[%(elem)s]) {
    for x in v { %(use)s }
}
'''
# Each change: (holder decl extras, how `go` is written given HOLD body with CHANGE, main)
def holder(body, extra='', sig='func go()', field='var shape: Shape', init='self.shape = Circle()'):
    return f'''object Holder {{
    {field}
    init() {{ {init} }}
{extra}    {sig} {{
{body}
    }}
}}
'''
def hold_body(h, place, use, change, elem):
    if h == 'loop':
        return f'''            for x in {place}{LP} {{
                {change}
                {use}
            }}'''
    if h == 'view_val':
        return f'''            val v = {place}{VC}
            {change}
            for x in v {{ {use} }}'''
    raise SystemExit(h)
def program(kind, h, ch):
    """The program of one cell, or None when the cell does not exist."""
    decl, init, path, use, elem = KINDS[kind]
    global VC, LP
    VC = '.bytes()' if kind == 'text' else '.view()'
    LP = '.bytes()' if kind == 'text' else ''
    pre = PRE % dict(decl=decl, init=init, use=use, elem=elem)
    lend = lambda call: f'''func lend(v: View[{elem}]) {{
    {call}
    for x in v {{ {use} }}
}}
'''
    def narrowed(recv, change):
        place = f'{recv}.shape.{path}'
        if h == 'view_lent':
            body = f'            lend({place}{VC})'
        else:
            body = hold_body(h, place, use, change, elem)
        return f'        if {recv}.shape is Circle {{\n{body}\n        }}'
    if ch == 'direct':
        if h == 'view_lent': return None
        return pre + holder(narrowed('self', 'self.shape = @Sq()@')) + 'func main() {\n    var h = Holder()\n    h.go()\n}\n'
    if ch == 'method':
        if h == 'view_lent': return None
        return pre + holder(narrowed('self', 'self.swap()'), extra='    func swap() { self.shape = @Sq()@ }\n') + 'func main() {\n    var h = Holder()\n    h.go()\n}\n'
    if ch == 'global':
        l = lend('change()') if h == 'view_lent' else ''
        return pre + l + holder(narrowed('self', 'change()')) + 'var gh = Holder()\nfunc change() { gh.shape = @Sq()@ }\nfunc main() { gh.go() }\n'
    if ch == 'fvalue':
        if h == 'view_lent':
            l = f'''func lend(v: View[{elem}], f: func() -> Void) {{
    f()
    for x in v {{ {use} }}
}}
'''
            body = f'        if self.shape is Circle {{\n            lend(self.shape.{path}{VC}, f)\n        }}'
            return pre + l + holder(body, sig='func go(f: func() -> Void)') + 'var gh = Holder()\nfunc change() { gh.shape = @Sq()@ }\nfunc main() { gh.go(change) }\n'
        return pre + holder(narrowed('self', 'f()'), sig='func go(f: func() -> Void)') + 'var gh = Holder()\nfunc change() { gh.shape = @Sq()@ }\nfunc main() { gh.go(change) }\n'
    if ch == 'lambda':
        if h == 'view_lent': return None
        return pre + holder(narrowed('self', 'f()'), sig='func go(f: func() -> Void)') + 'var gh = Holder()\nfunc main() {\n    gh.go(func() { gh.shape = @Sq()@ })\n}\n'
    if ch == 'local':
        # a local of interface type, given to a `var` parameter that is assigned
        if h == 'view_lent': return None
        place = f's.{path}'
        body = hold_body(h, place, use, 'rep(s)', elem)
        return pre + f"""func rep(var s: Shape) {{ s = @Sq()@ }}
func main() {{
    var s: Shape = Circle()
    if s is Circle {{
{body}
    }}
}}
"""
    if ch == 'holder_replaced':
        l = lend('change()') if h == 'view_lent' else ''
        return pre + l + holder(narrowed('self', 'change()')) + 'var gh = Holder()\nfunc change() { gh = @Holder()@ }\nfunc main() { gh.go() }\n'
    if ch == 'list_elem':
        # the interface value is an element of a list
        if h == 'view_lent':
            body = f'            lend(s.{path}{VC})'
            l = lend('change()')
        else:
            body = hold_body(h, f's.{path}', use, 'change()', elem); l = ''
        return pre + l + holder(f"""        for s in self.shapes {{
            if s is Circle {{
{body}
            }}
        }}""", field='var shapes: [Shape]', init='self.shapes = [Circle()]') + 'var gh = Holder()\nfunc change() { gh.shapes[0] = @Sq()@ }\nfunc main() { gh.go() }\n'
    if ch == 'iface_param':
        if h == 'view_lent': return None
        return pre + holder(narrowed('self', 'rep(self.shape)')) + 'func rep(var s: Shape) { s = @Sq()@ }\nfunc main() {\n    var h = Holder()\n    h.go()\n}\n'
    if ch == 'nested_holder':
        if h == 'view_lent': return None
        body = narrowed('self.h', 'self.swap()')
        return pre + holder('        println("-")') + f'''object Desk {{
    var h: Holder
    init() {{ self.h = Holder() }}
    func swap() {{ self.h.shape = @Sq()@ }}
    func go() {{
{body}
    }}
}}
func main() {{
    var d = Desk()
    d.go()
}}
'''
    if ch == 'iface_routed':
        # the change is made by a method called through another interface
        if h == 'view_lent': return None
        return pre + """interface Act { readonly func act() }
object Swap impl Act {
    var k: Int
    init() { self.k = 1 }
    readonly func act() { gh.shape = @Sq()@ }
}
object Idle impl Act {
    var k: Int
    init() { self.k = 1 }
    readonly func act() { val z = self.k }
}
""" + holder(narrowed('self', 'a.act()'), sig='func go(a: Act)') + """var gh = Holder()
func pick(n: Int) -> Act {
    if n > 0 { return Swap() }
    return Idle()
}
func main() {
    val a: Act = pick(1)
    gh.go(a)
}
"""
    if ch == 'optional':
        if h == 'view_lent': return None
        body = narrowed('self', 'self.swap()')
        return pre + holder(body, extra='    func swap() { self.shape = @null@ }\n', field='var shape: Shape?') + 'func main() {\n    var h = Holder()\n    h.go()\n}\n'
    raise SystemExit(ch)


MARKED = re.compile(r'[A-Za-z_.\[\]0-9]+ = @([A-Za-z()]+)@')


def written(p):
    """The program as it is written to the file."""
    return MARKED.sub(lambda m: m.group(0).replace('@', ''), p)


def reference(p):
    """The program with the change left out."""
    return MARKED.sub('val idle = 1', p)


def cells():
    for kind, h, ch in itertools.product(KINDS, HOLDS, CHANGES):
        p = program(kind, h, ch)
        if p is not None:
            yield f'{kind}__{h}__{ch}', p


def verdict(ironc, path):
    out = []
    for m in MODES:
        try:
            r = subprocess.run([ironc, 'check'] + m + [path], capture_output=True, timeout=300)
        except subprocess.TimeoutExpired:
            out.append('timeout')
            continue
        codes = sorted(set(re.findall(rb'error\[(E\d+)\]', r.stdout + r.stderr)))
        if r.returncode == 0:
            out.append('ok')
        else:
            out.append(b','.join(codes).decode() or f'rc{r.returncode}')
    return '/'.join(out)


def lines(b):
    return [l for l in b.split(b'\n') if l.strip()]


def build(ironc, path, binary):
    r = subprocess.run([ironc, 'build', '--no-borrow-check', path, '-o', binary],
                       capture_output=True, timeout=600)
    return r.returncode == 0, (r.stdout + r.stderr).decode(errors='replace')


def outcome(ironc, path, ref_path, valgrind):
    """What the program does when it is built without the rule."""
    binary = path[:-5] + '.bin'
    ok, log = build(ironc, path, binary)
    if not ok:
        return 'nobuild', log
    ok, log = build(ironc, ref_path, binary + '.ref')
    if not ok:
        return 'noref', log
    want = subprocess.run([binary + '.ref'], capture_output=True, timeout=120)
    if want.returncode != 0:
        return 'noref', (want.stdout + want.stderr).decode(errors='replace')
    cmd = (['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [binary]
    try:
        got = subprocess.run(cmd, capture_output=True, timeout=300)
    except subprocess.TimeoutExpired:
        return 'timeout', ''
    text = got.stdout + got.stderr
    detail = text.decode(errors='replace')[-1500:]
    if got.returncode == 77 or b'Invalid ' in text:
        return 'invalid', detail
    if b'iron: ' in got.stderr or b'panic' in got.stderr or got.returncode != 0:
        return 'stop', detail
    if lines(got.stdout) != lines(want.stdout):
        return 'wrong', detail
    return 'clean', detail


def run_cell(job):
    ironc, work, name, prog, valgrind = job
    path = os.path.join(work, name + '.iron')
    ref_path = os.path.join(work, name + '.ref.iron')
    with open(path, 'w') as f:
        f.write(written(prog))
    with open(ref_path, 'w') as f:
        f.write(reference(prog))
    v = verdict(ironc, path)
    rv = verdict(ironc, ref_path)
    what, detail = outcome(ironc, path, ref_path, valgrind)
    return name, v, rv, what, detail


def fixed_programs(ironc, work, valgrind, only):
    """The programs of the issues and the near misses."""
    failures = []
    count = 0
    for fn in sorted(os.listdir(FIXED)):
        if not fn.endswith('.iron') or only not in fn:
            continue
        count += 1
        path = os.path.join(FIXED, fn)
        v = verdict(ironc, path)
        first = open(path).readline()
        m = re.match(r'-- expect: (E\d+)( every build)?', first)
        if m:
            want = '/'.join([m.group(1) if m.group(2) else 'ok', m.group(1), m.group(1)])
            if v != want:
                failures.append((fn, 'verdict', f'{v}, expected {want}'))
            binary = os.path.join(work, fn[:-5] + '.bin')
            ok, log = build(ironc, path, binary)
            if not ok:
                failures.append((fn, 'nobuild', log))
                continue
            cmd = (['valgrind', '-q', '--error-exitcode=77'] if valgrind else []) + [binary]
            got = subprocess.run(cmd, capture_output=True, timeout=300)
            text = got.stdout + got.stderr
            m2 = re.search(r'^-- without the rule(, it does not print)?: (.*)$', open(path).read(), flags=re.M)
            marker = m2.group(2).encode() if m2 else b''
            if not m2:
                fails = False
            elif m2.group(1):
                fails = marker not in text
            elif marker == b'Invalid read' and not valgrind:
                fails = True
            else:
                fails = marker in text
            if not fails:
                failures.append((fn, 'runs', 'built without the rule it does not fail as its '
                                 f'`-- without the rule` line says\n{text.decode(errors="replace")[-800:]}'))
        else:
            if v != 'ok/ok/ok':
                failures.append((fn, 'verdict', f'{v}, expected ok/ok/ok'))
                continue
            binary = os.path.join(work, fn[:-5] + '.bin')
            r = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', binary], capture_output=True, timeout=600)
            if r.returncode != 0:
                failures.append((fn, 'nobuild', (r.stdout + r.stderr).decode(errors='replace')))
                continue
            cmd = (['valgrind', '-q', '--error-exitcode=77', '--leak-check=full'] if valgrind else []) + [binary]
            got = subprocess.run(cmd, capture_output=True, timeout=300)
            want = open(path[:-5] + '.expected', 'rb').read()
            if got.returncode != 0 or got.stdout != want:
                failures.append((fn, 'runs', (got.stdout + got.stderr).decode(errors='replace')[-1500:]))
    return count, failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--write', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    valgrind = not a.no_valgrind and shutil.which('valgrind') is not None
    if not valgrind and not a.no_valgrind:
        print('iface_field_assign_matrix: no valgrind, running without it')
    work = a.keep or tempfile.mkdtemp(prefix='iface_field_assign_')
    os.makedirs(work, exist_ok=True)
    expected = {}
    if os.path.exists(EXPECTED):
        for line in open(EXPECTED):
            if line.strip() and not line.startswith('#'):
                name, v, what = line.split()
                expected[name] = (v, what)
    jobs = [(a.ironc, work, name, p, valgrind) for name, p in cells() if a.only in name]
    failures = []
    table = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, v, rv, what, detail in ex.map(run_cell, jobs):
            table.append((name, v, what))
            on = v.split('/')[1]
            default = v.split('/')[0]
            # (E0370 is the rule for a change the function names itself: a
            # method of the holder called under a view of a part of it is
            # one, whatever the method does.)
            if rv != 'ok/ok/ok' and not (rv == v == 'E0370/E0370/E0370'):
                failures.append((name, 'reference', f'the program without the change is {rv}'))
            if what in ('noref', 'timeout') or (what == 'nobuild' and on == 'ok'):
                failures.append((name, what, detail))
            if on == 'ok' and what in ('invalid', 'wrong'):
                failures.append((name, 'accepted', f'accepted with the checker on, and it is {what}\n{detail}'))
            if on == 'ok' and what == 'stop' and name not in KNOWN:
                failures.append((name, 'accepted', f'accepted with the checker on, and it stops\n{detail}'))
            if on != 'ok' and name in KNOWN:
                failures.append((name, 'known', f'is {v} now: take it out of KNOWN ({KNOWN[name]})'))
            if default == 'ok' and '__view_' in name and what != 'clean':
                failures.append((name, 'view', f'a view accepted by the unchecked mode, and it is {what}\n{detail}'))
            if not a.write and not a.expect_broken:
                want = expected.get(name)
                # without valgrind an invalid read is seen only when it changes what is printed
                same_run = want and (want[1] == what or
                                     (not valgrind and want[1] == 'invalid' and what in ('wrong', 'stop', 'clean')))
                if not want or want[0] != v or not same_run:
                    failures.append((name, 'table', f'{v} {what}, expected {want}'))
    fixed_count, fixed_failures = fixed_programs(a.ironc, work, valgrind, a.only)
    failures += fixed_failures
    if a.write:
        with open(EXPECTED, 'w') as f:
            f.write('# program, `ironc check` without the checker / --borrow-check=on / strict,\n'
                    '# and what it does when built with --no-borrow-check (under valgrind).\n'
                    '# Written by iface_field_assign_matrix.py --write.\n')
            for name, v, what in sorted(table):
                f.write(f'{name} {v} {what}\n')
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for name, status, detail in failures:
        print(f'FAIL {name}: {status}\n{detail}\n')
    total = len(jobs) + fixed_count
    if a.expect_broken:
        print(f'iface_field_assign_matrix: {len(failures)} failures in {total} programs without the fix')
        if failures:
            print('iface_field_assign_matrix BROKEN-AS-EXPECTED')
            return 0
        return 1
    if failures:
        print(f'iface_field_assign_matrix: {len(failures)} failures in {total} programs')
        return 1
    print(f'iface_field_assign_matrix OK ({total} programs{"" if valgrind else ", no valgrind"})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
