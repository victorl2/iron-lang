#!/usr/bin/env python3
"""A view taken through another view after a write that ended only the views
of what was written (#2889): `val u = m[0].label.bytes()` after `put(m)`
replaced the element through `m` is a view of the new element.

Three tables.

    through   the write goes through the view `m`: what it writes, who makes
              it (a function, a lambda bound to a `val`, called where it is
              written, given to a function, ...), how the other view is
              taken (a place, a function that returns it, a `var` view
              parameter, a slice, another name of `m`) and when. Taken after
              the write it is accepted with the checker on; taken before it
              and read after it, it is an error.
    called    the write is made by a function that names the global, so
              E0377 alone sees it: every body by every change, with the
              verdict of each (CALLED). A view that is itself ended by the
              change stays an error where another is taken through it.
    operand   the write is made by an operand of what takes the new view,
              written after the view it is taken through
              (`label_and(m, change())`): `m` is read before the write, and a
              write that ends it is still an error.

matrix.py IRONC WORKDIR [-j N] [--stride N] [--only TEXT] [--list]

The verdict of every program is checked with --borrow-check=on, of one in
STRIDE with off and strict too, and such a one that is
accepted is built and run under valgrind. The programs an unchecked build stops
though they are right are named in stops_now()."""
import itertools
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object In {
    var label: String
    var items: [String]
    init(i: Int) {
        self.label = name(i)
        self.items = [name(i + 10), name(i + 20)]
    }
}
var gs: [In] = [In(1), In(2)]
var hs: [In] = [In(3), In(4)]
func label_of(w: View[In]) -> Bytes { return w[0].label.bytes() }
func items_of(w: View[In]) -> View[String] { return w[0].items.view() }
func back(w: View[In]) -> View[In] { return w }
func label_and(w: View[In], k: Int) -> Bytes { return w[k].label.bytes() }
func label_out(var d: Bytes, w: View[In]) { d = w[0].label.bytes() }
func items_out(var d: View[String], w: View[In]) { d = w[0].items.view() }
func view_out(var d: View[In], w: View[In]) { d = w }
func run(f: func() -> Void) { f() }
func give(f: func(ViewMut[In]) -> Void, w: ViewMut[In]) { f(w) }
'''

WRITES = {
    'element': 'w[0] = In(7)',
    'label': 'w[0].label = name(8)',
    'items': 'w[0].items = [name(9)]',
}
SOURCES = {'local': 'xs', 'global': 'gs', 'field': 'b.rows'}
# (what is written, where): each value of both comes up in some pair.
PAIRS = [('element', 'local'), ('element', 'global'), ('label', 'field'), ('items', 'global')]
WRITERS = ('function', 'lambda', 'second_name', 'in_place', 'given', 'nested', 'twice')
TAKES = {
    'bytes': ('b', '', 'm[0].label.bytes()'),
    'view': ('v', '', 'm[0].items.view()'),
    'deep': ('b', '', 'm[0].items[0].bytes()'),
    'call_bytes': ('b', '', 'label_of(m)'),
    'call_view': ('v', '', 'items_of(m)'),
    'back': ('b', 'back(m)', '@[0].label.bytes()'),
    'slice': ('b', 'm.slice(0, 1)', '@[0].label.bytes()'),
    'alias': ('b', '', 'm2[0].label.bytes()'),
    'out_bytes': ('b', '', 'label_out'),
    'out_view': ('v', '', 'items_out'),
}
WHENS = {'again': 'accept', 'new': 'accept', 'round': 'accept', 'branch': 'accept',
         'before': 'reject', 'round_before': 'reject'}


def through(write, source, writer, take, when):
    body, x = WRITES[write], SOURCES[source]
    lam = f'func(w: ViewMut[In]) {{\n        {body}\n    }}'
    top, pre, call = '', '', 'put(m)'
    if writer == 'function':
        top = f'func put(w: ViewMut[In]) {{ {body} }}\n'
    elif writer in ('lambda', 'twice'):
        pre = f'    val put = {lam}\n'
        if writer == 'twice':
            call = 'put(m)\n    put(m)'
    elif writer == 'second_name':
        pre = f'    val first = {lam}\n    val put = first\n'
    elif writer == 'in_place':
        call = f'{lam}(m)'
    elif writer == 'given':
        call = f'give({lam}, m)'
    elif writer == 'nested':
        pre = f'    val inner = {lam}\n    val put = func(q: ViewMut[In]) {{\n        inner(q)\n    }}\n'
    if source == 'local':
        pre += '    var xs = [In(1), In(2)]\n'
    elif source == 'field':
        top += 'object Bag {\n    var rows: [In]\n    init() { self.rows = [In(1), In(2)] }\n}\n'
        pre += '    var b = Bag()\n'
    kind, step, expr = TAKES[take]
    if kind == 'v':
        pre += '    val other = ["zz"]\n'
    empty = '"zz".bytes()' if kind == 'b' else 'other.view()'
    count = itertools.count()

    def taken(name, how):
        """`how`: `val`, `var`, or '' for a variable there is already."""
        if take.startswith('out'):
            new = f'    var {name} = {empty}\n' if how else ''
            return f'{new}    {expr}({name}, m)\n'
        t = f't{next(count)}'
        first = f'    val {t} = {step}\n' if step else ''
        return f'{first}    {how + " " if how else ""}{name} = {expr.replace("@", t)}\n'

    def show(name):
        return f'    println("{{{name}[0]}}")\n'

    call = f'    {call}\n'
    s = pre + f'    val m = {x}.view_mut()\n'
    if take == 'alias':
        s += '    val m2 = m\n'
    if when == 'again':
        s += taken('v', 'var') + show('v') + call + taken('v', '') + show('v')
    elif when == 'new':
        s += taken('v', 'val') + show('v') + call + taken('u', 'val') + show('u')
    elif when == 'round':
        s += '    for i in range(2) {\n' + call + taken('u', 'val') + show('u') + '    }\n'
    elif when == 'branch':
        s += (taken('v', 'var') + f'    if {x}.len() > 1 {{\n' + call + taken('v', '') + '    }\n' +
              show('v'))
    elif when == 'before':
        s += taken('v', 'val') + call + taken('u', 'val') + show('u') + show('v')
    elif when == 'round_before':
        s += (taken('v', 'var') + '    for i in range(2) {\n' + call + show('v') + taken('v', '') +
              '    }\n')
    return top, s


# A view `ends` with these changes: one of the list `gs`, of the String or
# of the list in its first element. `#` in a body is where the change is.
CHANGES = {
    'clear': 'gs.clear()',
    'push': 'gs.push(In(9))',
    'element': 'gs[0] = In(7)',
    'label': 'gs[0].label = name(8)',
    'items': 'gs[0].items = [name(9)]',
    'item_push': 'gs[0].items.push(name(5))',
    'twin': 'hs[0] = In(7)',
}
LIST = {'clear', 'push'}
LABEL = LIST | {'element', 'label'}
ITEMS = {'clear', 'element', 'items', 'item_push'}
ANY = set(CHANGES) - {'twin'}
SHOW = '    println("{u[0]}")\n'
CALLED = {
    'taken_after': (LIST, '#    val u = m[0].label.bytes()\n' + SHOW),
    'taken_before': (LABEL, '    val u = m[0].label.bytes()\n#' + SHOW),
    'taken_between': (LABEL, '#    val u = m[0].label.bytes()\n#' + SHOW),
    'through_items': (ITEMS, '    val r = m[0].items.view()\n#    val u = r[0].bytes()\n' + SHOW),
    'through_result': (ANY, '    val r = items_of(m)\n#    val u = r[0].bytes()\n' + SHOW),
    'through_slice': (LIST, '    val t = m.slice(0, 1)\n#    val u = t[0].label.bytes()\n' + SHOW),
    'slice_of_bytes': (LABEL, '    val b = m[0].label.bytes()\n#    val u = b.slice(1, 4)\n' + SHOW),
    'result_after': (LIST, '#    val u = label_of(m)\n' + SHOW),
    'out_after': (LIST, '    var u = "zz".bytes()\n#    label_out(u, m)\n' + SHOW),
    'view_out_after': (LIST, '    var t = hs.view()\n#    view_out(t, m)\n'
                             '    val u = t[0].label.bytes()\n' + SHOW),
    'round_after': (LIST, '    for i in range(2) {\n#    val u = m[0].label.bytes()\n' + SHOW +
                    '    }\n'),
    'round_before': (LABEL, '    var u = "zz".bytes()\n    for i in range(2) {\n' + SHOW +
                     '    u = m[0].label.bytes()\n#    }\n'),
    # The variable of a loop is a name for its element and is not read as a
    # view is: what reached it goes on to what is taken through it.
    'loop_variable': (ANY, '    for r in m {\n#    val u = r.label.bytes()\n' + SHOW + '    }\n'),
    'loop_variable_items': (ANY, '    for r in m {\n#    val t = r.items.view()\n'
                                 '    val u = t[0].bytes()\n' + SHOW + '    }\n'),
    'two_sources': (LIST, '    var t = hs.view()\n    if hs.len() > 1 { t = m }\n'
                          '#    val u = t[0].label.bytes()\n' + SHOW),
}

# `@` is a call that makes the change and returns 0. The first set is what
# ends the view that is read after it.
OPERANDS = {
    'argument': (LIST, '    val u = label_and(m, @)\n' + SHOW),
    'argument_view': (LIST, '    val u = items_and(m, @)\n' + SHOW),
    'argument_back': (LIST, '    val t = back_and(m, @)\n    val u = t[0].label.bytes()\n' + SHOW),
    'argument_out': (LIST, '    var u = "zz".bytes()\n    out_and(u, m, @)\n' + SHOW),
    'argument_nested': (LIST, '    val u = label_and(back(m), @)\n' + SHOW),
    'slice_bound': (LIST, '    val t = m.slice(0, @ + 1)\n    val u = t[0].label.bytes()\n' + SHOW),
    'index': (LIST, '    val u = m[@].label.bytes()\n' + SHOW),
    'slice_of_bytes': (LABEL, '    val b = m[0].label.bytes()\n    val u = b.slice(@, 4)\n' + SHOW),
}
OPERAND_TOP = '''func items_and(w: View[In], k: Int) -> View[String] { return w[k].items.view() }
func back_and(w: View[In], k: Int) -> View[In] { return w }
func out_and(var d: Bytes, w: View[In], k: Int) { d = w[k].label.bytes() }
'''


# A view of a part of the variable of a loop over a view is left to the
# generated code by an unchecked build, which keeps the element for the round
# or stops at the change: accepted there, and it runs or stops with a message.
IN_ROUND = ('called-loop_variable-', 'called-loop_variable_items-')
STOPS = ('iron: value changed while', 'iron: list changed while')
# What a write made by a function value ends, by the view taken.
ENDED_BY_WRITE = {'out_bytes': ('element', 'label'), 'out_view': ('element', 'items')}


def stops_now(name):
    """#3239: a view variable given to a `var` view parameter that only
    assigns it counts as read there, so an unchecked build pins the view before
    it over a function value and stops at the write, which is right."""
    part = name.split('-')
    return (part[0] == 'through' and part[1] in ENDED_BY_WRITE.get(part[4], ()) and
            part[3] in ('lambda', 'second_name', 'given', 'nested', 'twice') and
            part[5] in ('again', 'branch'))


def cells():
    for (write, source), writer, take, when in itertools.product(PAIRS, WRITERS, TAKES, WHENS):
        yield (f'through-{write}-{source}-{writer}-{take}-{when}', WHENS[when],
               *through(write, source, writer, take, when))
    for body, change, route in itertools.product(CALLED, CHANGES, ('function', 'given')):
        # (A lambda that assigns under a global it captures is E0370.)
        do = 'change()' if route == 'function' else 'run(func() { change() })'
        ends, text = CALLED[body]
        yield (f'called-{body}-{change}-{route}', 'reject' if change in ends else 'accept',
               f'func change() {{ {CHANGES[change]} }}\n',
               '    val m = gs.view()\n' + text.replace('#', f'    {do}\n'))
    for body, change in itertools.product(OPERANDS, CHANGES):
        ends, text = OPERANDS[body]
        yield (f'operand-{body}-{change}-function', 'reject' if change in ends else 'accept',
               OPERAND_TOP + f'func change() -> Int {{\n    {CHANGES[change]}\n    return 0\n}}\n',
               '    val m = gs.view()\n' + text.replace('@', 'change()'))
    for body, write in itertools.product(('argument', 'argument_view', 'argument_out',
                                          'argument_nested', 'index'), WRITES):
        lam = f'    val put = func(w: ViewMut[In]) -> Int {{\n        {WRITES[write]}\n        return 0\n    }}\n'
        yield (f'operand-{body}-{write}-lambda', 'accept', OPERAND_TOP,
               lam + '    val m = gs.view_mut()\n' + OPERANDS[body][1].replace('@', 'put(m)'))


def run(cmd, **kw):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300, **kw)
    return p.returncode, p.stdout.decode('utf-8', 'replace')


def check(ironc, work, name, want, top, body, whole):
    path = os.path.join(work, name + '.iron')
    text = (f'{PRELUDE}{top}func scenario() {{\n{body}}}\n'
            'func main() {\n    scenario()\n    println("end")\n}\n')
    with open(path, 'w') as f:
        f.write(text)
    modes = ['--borrow-check=on']
    if whole:
        modes += ['--borrow-check=strict', '--borrow-check=off']
    for mode in modes:
        rc, out = run([ironc, 'check', mode, path], cwd=work)
        codes = set(re.findall(r'error\[(E\d+)\]', out))
        if mode == '--borrow-check=off' and rc == 0 and name.startswith(IN_ROUND):
            continue
        if want == 'accept':
            good = rc == 0 and not codes
        else:
            good = rc != 0 and bool(codes) and codes <= {'E0370', 'E0377'}
        if not good:
            return f'{name}: want {want} ({mode}), got {sorted(codes) or "accepted"} (exit {rc})\n{out}'
    if not whole or (want != 'accept' and (rc != 0 or not name.startswith(IN_ROUND))):
        return None
    binary = os.path.join(work, name + '.bin')
    rc, out = run([ironc, 'build', '--borrow-check=off', path, '-o', binary], cwd=work)
    if rc != 0:
        return f'{name}: does not build\n{out}'
    rc, out = run(['valgrind', '-q', '--error-exitcode=77', binary], cwd=work)
    os.remove(binary)
    if want != 'accept' and rc != 77 and any(s in out for s in STOPS):
        return None
    if want == 'accept' and stops_now(name):
        if rc != 77 and any(s in out for s in STOPS):
            return None
        return f'{name}: want the stop of #3239, got exit {rc}: take it out of stops_now() if it is fixed\n{out}'
    if rc != 0 or not out.endswith('end\n'):
        return f'{name}: accepted, and it fails (exit {rc})\n{out}'
    return None


def main():
    args = sys.argv[1:]

    def option(flag, default):
        if flag not in args:
            return default
        at = args.index(flag)
        value = args[at + 1]
        del args[at:at + 2]
        return value
    jobs, stride = int(option('-j', 2)), int(option('--stride', 1))
    only = option('--only', '')
    all_cells = [c for c in cells() if only in c[0]]
    if '--list' in args:
        for c in all_cells:
            print(c[1], c[0])
        return
    ironc, work = os.path.abspath(args[0]), os.path.abspath(args[1])
    if not shutil.which('valgrind'):
        print('view_taken_after_write SKIPPED (no valgrind)')
        return
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(jobs) as pool:
        found = list(pool.map(lambda ic: check(ironc, work, *ic[1], ic[0] % stride == 0),
                              enumerate(all_cells)))
    failed = [f for f in found if f]
    for f in failed:
        print('FAIL', f)
    if failed:
        sys.exit(f'view_taken_after_write: {len(failed)} of {len(all_cells)} cells failed')
    counts = {w: sum(c[1] == w for c in all_cells) for w in ('reject', 'accept')}
    shutil.rmtree(work, ignore_errors=True)
    print(f'view_taken_after_write OK ({len(all_cells)} programs: {counts})')


if __name__ == '__main__':
    main()
