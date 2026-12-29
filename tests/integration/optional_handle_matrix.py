#!/usr/bin/env python3
"""An optional handle given to a task answers as the plain one does (#3785).

`shared T?` holds an object as `shared T` does, and is given another by the
same statements. The thread rule (manual 6.9.8) followed only the plain
handle through an assignment: `o = cell`, then a task that captures `o` or a
copy of it, was accepted beside a write of `cell`. Every program here is
written twice, with `shared Cell?` and with `shared Cell`, and both must have
one verdict: in a function marked `//iron:borrow`, with `--borrow-check=on`
and with `strict`. Where the statements stand in the body of the function the
verdict itself is held too: E0379 for a race, none for a program without one.

    optional_handle_matrix.py IRONC [--jobs N] [--keep DIR] [-k TEXT]
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

PRELUDE = '''object Cell {
    var v: Int
    init(v: Int) { self.v = v }
    func bump() { self.v += 1 }
}
object Holder {
    var c: {T}
    init(c: {T}) { self.c = c }
}
func look(c: shared Cell) -> Int {
    var s = 0
    for k in range(20000) { s = s + c.v }
    return s
}
func write(c: {T}) { {if c} { for k in range(20000) { c.v += 1 } } }
func pass(c: {T}) -> {T} { return c }
func set(var d: {T}, c: shared Cell) { d = c }
'''

# How the handle `d` of the task comes to hold `cell`.
ROUTES = {
    'val':        'val d: {T} = cell',
    'val_copy':   'val o: {T} = cell\nval d = o',
    'assigned':   'var o: {T} = {none}\no = cell\nval d = o',
    'replaced':   'var o: {T} = shared Cell(9)\no = cell\nval d = o',
    'given_back': 'var o: {T} = cell\no = shared Cell(1)\no = cell\nval d = o',
    'one_way':    'var o: {T} = {none}\nif cell.v == 0 { o = cell }\nval d = o',
    'in_a_loop':  'var e: {T} = {none}\nvar o: {T} = {none}\nfor q in range(3) { o = e e = cell }\nval d = o',
    'chain':      'var e: {T} = {none}\nvar o: {T} = {none}\ne = cell\no = e\nval d = o',
    'plain_var':  'var e = shared Cell(9)\ne = cell\nval d: {T} = e',
    'set':        'var o: {T} = {none}\nset(o, cell)\nval d = o',
    'let_go':     'var o: {T} = cell\nval d = o\no = {none}',
}

TASK_READS = 'spawn("t") { println("task {look(d)}") return 0 }'
TASK_WRITES = {
    'method':   'd.bump()',
    'function': 'write(d)',
    'copy':     'val q: {T} = d\n{if q} { q.bump() }',
    'field':    'val h = Holder(d)\nval q = h.c\n{if q} { q.bump() }',
    'result':   'val q = pass(d)\n{if q} { q.bump() }',
}
STARTER_WRITES = {
    'plain':    'cell.bump()',
    'function': 'write(cell)',
    'copy':     'val r: {T} = cell\n{if r} { r.bump() }',
}
READ = 'println("{cell.v}")'

PLACES = {
    'body':   lambda s: s,
    'if':     lambda s: 'if cell.v == 0 {\n' + s + '\n}',
    'else':   lambda s: 'if cell.v == 7 { println("no") } else {\n' + s + '\n}',
    'match':  lambda s: 'match cell.v {\n    0 -> {\n' + s + '\n}\n    else -> {}\n}',
    'for':    lambda s: 'for z in range(1) {\n' + s + '\n}',
    'while':  lambda s: 'var z = 0\nwhile z < 1 {\nz += 1\n' + s + '\n}',
    'lambda': lambda s: 'val run = func() {\n' + s + '\n}\nrun()',
}


def spell(text, optional):
    """The text with the optional handle, or with the plain one."""
    text = text.replace('{T}', 'shared Cell?' if optional else 'shared Cell')
    text = text.replace('{none}', 'null' if optional else 'shared Cell(8)')
    return re.sub(r'\{if (\w+)\}', r'if \1 != null' if optional else 'if 1 == 1', text)


def programs():
    """name: (text, whether it races, or None where only one verdict for
    both spellings is asked)."""
    out = {}

    def add(name, body, races, cell='val cell = shared Cell(0)'):
        out[name] = (PRELUDE + '//iron:borrow\nfunc main() {\n' + cell + '\n' + body + '\n}\n', races)

    for rn, route in ROUTES.items():
        for pn, place in PLACES.items():
            # (What a callee gives a `var` parameter is #2553, for both.)
            held = pn == 'body' and rn != 'set'
            use = lambda s: route + '\n{if d} {\n' + s + '\n}'
            for wn, wr in STARTER_WRITES.items():
                if not held and wn != 'plain':
                    continue
                add(f'{rn}.{pn}.reader.{wn}', place(use(TASK_READS)) + '\n' + wr, True if held else None)
            for wn, wr in TASK_WRITES.items():
                if not held and wn != 'method':
                    continue
                add(f'{rn}.{pn}.writer.{wn}', place(use('spawn("t") {\n' + wr + '\nreturn 0\n}')) + '\n' + READ,
                    True if held else None)
            # The write stands beside the task, in the same block.
            add(f'{rn}.{pn}.beside', place(use(TASK_READS + '\ncell.bump()')), True if held else None)
            # No race: awaited, only readers, written before, another object.
            wait = 'val t = ' + TASK_READS + '\nval r = await t'
            add(f'{rn}.{pn}.awaited', place(use(wait)) + '\ncell.bump()', False if held else None)
            add(f'{rn}.{pn}.readers', place(use('spawn("t") { println("{d.v}") return 0 }')) + '\n' + READ,
                False if held else None)
            add(f'{rn}.{pn}.before', 'cell.bump()\n' + place(use(TASK_READS)), False if held else None)
            add(f'{rn}.{pn}.other', 'val mine = shared Cell(5)\n' + place(use(TASK_READS)) + '\nmine.bump()',
                False if held else None)
    for pn, place in PLACES.items():
        held = pn == 'body'
        # The task holds the object no longer named by `o`, or another one.
        moved = 'var o: {T} = cell\no = shared Cell(3)\nval d = o\n{if d} { ' + TASK_READS + ' }'
        add(f'moved_on.{pn}', place(moved) + '\ncell.bump()', False if held else None)
        # The optional handle is the starter's, and the task has the plain one.
        back = TASK_READS.replace('(d)', '(cell)') + '\nvar o: {T} = {none}\no = cell\n{if o} { o.bump() }'
        add(f'starter.{pn}', place(back), True if held else None)
    # An outer handle keeps the object of the turn before.
    add('turn', 'var last: {T} = {none}\nfor i in range(2) {\n    val cell = shared Cell(i)\n'
        '    {if last} { last.bump() }\n    val d: {T} = cell\n    {if d} { ' + TASK_READS + ' }\n    last = cell\n}',
        None, cell='')
    return out


def verdict(ironc, path, mode):
    cmd = [ironc, 'check'] + ([f'--borrow-check={mode}'] if mode else []) + [path]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
    codes = sorted(set(re.findall(r'error\[(E\d+)\]', p.stdout)))
    if p.returncode == 0 and not codes:
        return 'accepted'
    return ' '.join(codes) or f'exit code {p.returncode}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('-k', default='')
    args = ap.parse_args()
    todo = {n: p for n, p in programs().items() if args.k in n}
    with tempfile.TemporaryDirectory() as tmp:
        base = args.keep or tmp
        os.makedirs(base, exist_ok=True)

        def one(item):
            name, (text, races) = item
            got = {}
            for kind in ('optional', 'plain'):
                src = spell(text, kind == 'optional')
                path = os.path.join(base, f'{name}.{kind}.iron')
                bare = os.path.join(base, f'{name}.{kind}.nomark.iron')
                with open(path, 'w') as f:
                    f.write(src)
                with open(bare, 'w') as f:
                    f.write(src.replace('//iron:borrow\n', ''))
                got[kind] = [verdict(args.ironc, path, None), verdict(args.ironc, bare, 'on'),
                             verdict(args.ironc, bare, 'strict')]
            bad = []
            if got['optional'] != got['plain']:
                bad.append(f'{name}: optional {got["optional"]}, plain {got["plain"]}')
            if set(got['optional'] + got['plain']) - {'accepted', 'E0379'}:
                bad.append(f'{name}: not a verdict of the thread rule: {got}')
            want = {True: 'E0379', False: 'accepted'}.get(races)
            if want and set(got['optional']) != {want}:
                bad.append(f'{name}: {got["optional"]}, expected {want}')
            return bad, got['optional'][0]

        with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
            results = list(ex.map(one, todo.items()))
    bad = [b for r, _ in results for b in r]
    for b in bad:
        print('FAIL ' + b)
    refused = sum(v == 'E0379' for _, v in results)
    print(f'{len(todo)} programs in two spellings and three modes, {refused} refused')
    if bad or not todo:
        print(f'optional_handle_matrix FAILED ({len(bad)})')
        return 1
    print('optional_handle_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
