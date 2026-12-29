#!/usr/bin/env python3
"""A function that loops while it holds a view of a global it was reached
through, and a change of that global under its other name (#2996).

    matrix.py IRONC WORK_DIR [-j N] [--stride N] [--only NAME]

The call that gives the function one place for both names is told of every
hold the function has there: the loop, which a build without the checker pins or keeps
for the round, and the view, which nothing keeps. The loop used to be the
only one told, and is an error of the checker alone.

Every program is one held shape by one change by one way of reaching the
place by one way of making the change. What is asked of each:

  every    E0377 from a plain `ironc check`; built with the rule waived the
           run reads freed memory or stops
  checker  accepted by a check with the checker off, E0377 with --borrow-check=on, and the
           run reads no freed memory (it may stop at the pin of the loop)
  right    accepted in both modes, and runs clean

The verdicts are asked of every program; one in --stride is built and run
under valgrind. SKIPPED without valgrind."""
import argparse
import concurrent.futures as cf
import os
import re
import shutil
import subprocess
import sys

NAME = 'func name(i: Int) -> String { return "name number {i} long enough for the heap" }\n'

# How the function holds the list `P.xs` in a loop: the text before the call
# that makes the change, the text after it, and the closing.
HELD = {
    'val_view': ('val v = P.xs.view()\nfor s in v {', 'println("{s}")\n}'),
    'var_view': ('var v = P.xs.view()\nfor s in v {', 'println("{s}")\n}'),
    'view_mut': ('val v = P.xs.view_mut()\nfor s in v {', 'println("{s}")\n}'),
    'slice': ('val v = P.xs.view().slice(0, 2)\nfor s in v {', 'println("{s}")\n}'),
    'after_loop': ('val v = P.xs.view()\nfor s in v {', '}\nprintln("{v[0]}")'),
    'in_list_loop': ('for s in P.ys {\nval v = P.xs.view()', 'println("{s} {v[0]}")\n}'),
    'bytes_own_loop': ('for s in P.xs {\nval b = P.xs[0].bytes()', 'println("{s} {b[0]}")\n}'),
    'bytes_view_loop': ('val v = P.xs.view()\nfor s in v {\nval b = P.xs[0].bytes()',
                        'println("{s} {b[0]}")\n}'),
}
# The change of the list `G.xs`. `both`: the loop's list changes as well, so
# that the loop is told first.
CHANGE = {
    'grow': 'G.ys[0] = name(8)\nfor k in range(40) { G.xs.push(name(k)) }',
    'replace': 'G.ys[0] = name(8)\nG.xs = [name(7), name(8)]',
    'element': 'G.xs[0] = name(9)',
}
# The view is ended by the change; the others are left to the round.
ENDED = {(h, c) for h in HELD for c in ('grow', 'replace')} | {
    ('bytes_own_loop', 'element'), ('bytes_view_loop', 'element')}
# A String in an element that is replaced frees the text a view of it reads;
# a list view reads the slot, where the new text is.
STORE = '''object Store {
var xs: [String]
var ys: [String]
init() {
self.xs = [name(0), name(1), name(2)]
self.ys = [name(3), name(4)]
}
METHODS}
'''
MORE = 'func more() {\nCHANGE\n}\n'
DROP = '''object Late {
var n: Int
init() { self.n = 1 }
drop {
CHANGE
}
}
'''


def body(held, change, by, place):
    before, after = HELD[held]
    if by == 'statement':
        event = change
    elif by == 'drop_block':
        event = 'if true {\nval late = Late()\nprintln("{late.n}")\n}'
    else:
        event = 'more()'
    return f'{before}\n{event}\n{after}'.replace('P.', place)


REACH = ('method', 'var_param', 'chain', 'element', 'other_name', 'function_value')
BY = ('function', 'statement', 'drop_block')


def program(held, change, reach, by):
    g = 'stores[0].' if reach == 'element' else 'store.'
    ch = CHANGE[change].replace('G.', g)
    place = 'self.'
    own = ch
    if reach == 'other_name':
        # The view is taken through the global, the change is the receiver's.
        if by != 'statement':
            return None
        place, own = 'store.', CHANGE[change].replace('G.', 'self.')
    if reach in ('var_param', 'function_value'):
        place = 'h.'
    if reach == 'function_value' and by == 'statement':
        return None
    text = body(held, own, by, place)
    run = f'func run() {{\n{text}\n}}\n'
    out = NAME
    if reach == 'var_param':
        out += STORE.replace('METHODS', '') + f'func run(var h: Store) {{\n{text}\n}}\n'
        main = 'run(store)'
    elif reach == 'function_value':
        # The function is called by the one it is given to, with the view.
        out += STORE.replace('METHODS', '')
        text = text.replace('h.xs.view()', 'w').replace('h.', 'store.')
        if 'w' not in text.split() and '= w\n' not in text:
            return None
        out += f'func run(w: View[String]) {{\n{text}\n}}\n'
        out += 'func apply(f: func(View[String]) -> Void) { f(store.xs.view()) }\n'
        main = 'apply(run)'
    elif reach == 'chain':
        out += STORE.replace('METHODS', run.replace('run()', 'inner()') +
                             'func run() { self.inner() }\n')
        main = 'store.run()'
    else:
        out += STORE.replace('METHODS', run)
        main = g + 'run()'
    out += 'var stores: [Store] = [Store(), Store()]\n' if reach == 'element' \
        else 'var store = Store()\n'
    if by == 'function':
        out += MORE.replace('CHANGE', ch)
    elif by == 'drop_block':
        out += DROP.replace('CHANGE', ch)
    return out + f'func main() {{ {main} }}\n'


def right_programs():
    """Programs that stay accepted: the change is of something else, or no
    view is read after it. And what the round keeps, left to the checker."""
    loop = 'val v = self.xs.view()\nfor s in v {\nmore()\nprintln(s)\n}'
    grow = 'for k in range(40) { store.xs.push(name(k)) }'

    def one(text, change, main='store.run()', extra=''):
        return (NAME + STORE.replace('METHODS', f'func run() {{\n{text}\n}}\n') +
                f'var store = Store()\n{extra}func more() {{\n{change}\n}}\n'
                f'func main() {{\n{main}\n}}\n')
    yield 'right', 'near-other_field', one(loop, 'store.ys.push(name(5))')
    yield 'right', 'near-reads', one(loop, 'println("{store.xs.len()}")')
    yield 'right', 'near-other_receiver', one(loop, grow, 'var mine = Store()\nmine.run()')
    yield 'right', 'near-other_global', one(loop, grow, 'other.run()', 'var other = Store()\n')
    yield 'right', 'near-copy', one(
        'val c = self.xs.copy()\nval v = c.view()\nfor s in v {\nmore()\nprintln(s)\n}', grow)
    yield 'right', 'near-after', one(
        'val v = self.xs.view()\nfor s in v { println(s) }\nmore()', grow)
    yield 'right', 'near-taken_again', one(
        'var v = self.ys.view()\nfor s in v {\nmore()\nv = self.xs.view()\n'
        'println("{s} {v[0]}")\n}', grow)
    # The loop is left before it reads the view again: the loop alone is
    # held, which is for the checker.
    yield 'checker', 'near-leaves', one(
        'val v = self.xs.view()\nfor s in v {\nprintln(s)\nmore()\nbreak\n}', grow)
    # A view of a part of the variable of the loop: kept for the round, or
    # pinned with it.
    row = ('object Row {\nvar label: String\nvar tags: [String]\ninit(i: Int) {\n'
           'self.label = name(i)\nself.tags = [name(i + 1), name(i + 2)]\n}\n}\n'
           'object Table {\nvar rows: [Row]\ninit() { self.rows = [Row(1), Row(5)] }\n'
           'func run() {\nLOOP\n}\n}\nvar table = Table()\nfunc more() { CHANGE }\n'
           'func main() { table.run() }\n')
    for over, head in (('list', 'for r in self.rows {'),
                       ('view', 'val v = self.rows.view()\nfor r in v {')):
        for part, take, change in (
                ('text', 'r.label.bytes()', 'table.rows[0].label = name(9)'),
                ('tags', 'r.tags.view()', 'table.rows[0].tags = [name(9)]')):
            yield 'checker', f'kept-{over}-{part}', NAME + row.replace(
                'LOOP', f'{head}\nval b = {take}\nmore()\nprintln("{{b[0]}}")\n}}').replace(
                'CHANGE', change)
        # Not kept by the round: an element of a list in the variable.
        yield 'every', f'kept-{over}-element_of_tags', NAME + row.replace(
            'LOOP', f'{head}\nval b = r.tags[0].bytes()\nmore()\nprintln("{{b[0]}}")\n}}').replace(
            'CHANGE', 'table.rows[0].tags[0] = name(9)')


def programs():
    for held in HELD:
        for change in CHANGE:
            for reach in REACH:
                for by in BY:
                    src = program(held, change, reach, by)
                    if src is None:
                        continue
                    want = 'every' if (held, change) in ENDED else 'checker'
                    # Nothing the function holds is touched.
                    if change == 'element' and held in ('after_loop', 'in_list_loop'):
                        want = 'checker' if held == 'after_loop' else 'right'
                    yield want, f'{held}-{change}-{reach}-{by}', src
    yield from right_programs()


CODE = re.compile(r'error\[(E\d+)\]')


def run_one(job):
    ironc, work, want, name, src, prove = job
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, 'p.iron')
    with open(path, 'w') as f:
        f.write(src)

    def check(*flags):
        r = subprocess.run([ironc, 'check', '--borrow-check=off', *flags, path], capture_output=True, text=True,
                           timeout=120, cwd=d)
        return r.returncode, sorted(CODE.findall(r.stdout + r.stderr)), r.stdout + r.stderr
    bad = []
    rc, codes, text = check()
    plain = (['E0377'] if want == 'every' else [])
    if set(codes) != set(plain) or (rc != 0) != bool(plain):
        bad.append(f'check with the checker off: {codes or "accepted"}, wanted {want}')
    rc, codes, text = check('--borrow-check=on')
    checked = [] if want == 'right' else ['E0377']
    if set(codes) != set(checked) or (rc != 0) != bool(checked):
        bad.append(f'--borrow-check=on: {codes or "accepted"}, wanted {want}')
    if prove and not bad:
        exe = os.path.join(d, 'p')
        flags = ['--no-borrow-check'] if want == 'every' else []
        r = subprocess.run([ironc, 'build', '--borrow-check=off', *flags, path, '-o', exe], capture_output=True,
                           text=True, timeout=300, cwd=d)
        if not os.path.exists(exe):
            bad.append('does not build: ' + (r.stdout + r.stderr)[:200])
        else:
            r = subprocess.run(['valgrind', '-q', '--error-exitcode=99', exe],
                               capture_output=True, text=True, errors='replace', timeout=300,
                               cwd=d)
            reads = 'Invalid read' in r.stderr
            if want == 'every' and not reads and r.returncode == 0:
                bad.append('rejected, and runs clean with the rule waived')
            if want != 'every' and reads:
                bad.append('accepted by a build without the checker, and reads freed memory')
            if want == 'right' and r.returncode != 0:
                bad.append(f'a right program that ends with {r.returncode}')
    shutil.rmtree(d, ignore_errors=True) if not bad else None
    return want, name, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=4)
    ap.add_argument('--stride', type=int, default=1)
    ap.add_argument('--only')
    a = ap.parse_args()
    if not shutil.which('valgrind'):
        print('view_loop_of_callee_matrix SKIPPED: no valgrind')
        return 0
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    jobs = [(os.path.abspath(a.ironc), os.path.abspath(a.work), want, name, src,
             n % a.stride == 0)
            for n, (want, name, src) in enumerate(programs()) if not a.only or a.only in name]
    count, failed = {}, 0
    with cf.ThreadPoolExecutor(a.j) as pool:
        for want, name, bad in pool.map(run_one, jobs):
            count[want] = count.get(want, 0) + 1
            for line in bad:
                failed += 1
                print(f'FAIL {name}: {line}')
    said = ', '.join(f'{count[k]} {k}' for k in sorted(count))
    print(f'{len(jobs)} programs ({said}), {sum(j[5] for j in jobs)} run')
    print('view_loop_of_callee_matrix ' + ('FAILED' if failed else 'OK'))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
