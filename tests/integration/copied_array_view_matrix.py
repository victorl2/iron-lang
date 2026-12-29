#!/usr/bin/env python3
"""A view of a `val` copy of a place that keeps an array in its bytes (#3223):
every combination of what is copied, where it is copied from and how the
copy is read.

A `val` binding of an array of fixed size, of a bounded vector or of a value
that holds one is a value of its own (section 2.3): what is written to the
place it was copied from afterwards is not seen through it, nor through a
view of it. Each program copies a value that holds 3, reads it, has the
place written with 7 by a function it cannot see into, and reads the copy
again. It must print 3 twice.

  kind    what is copied (KINDS), and how the copy is read
  source  the place it is copied from (SOURCES)

ROUTES holds the programs that do not fit the product: a `var` copy, a
parameter, `.copy()`, the payload of an enum, a temporary, a null test.

usage: copied_array_view_matrix.py IRONC [--jobs N] [--only TEXT]
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

DECLS = '''interface Last { readonly func last() -> Int }
object Pair impl Last {
    val a: Int
    val b: Int
    readonly func twice(f: func() -> Void) -> Int {
        val before = self.b
        f()
        return before * 10 + self.b
    }
    readonly func last() -> Int { return self.b }
}
object Row impl Last {
    val xs: [Int; 3]
    val n: Int
    readonly func twice(f: func() -> Void) -> Int {
        val before = self.xs[2]
        f()
        return before * 10 + self.xs[2]
    }
    readonly func last() -> Int { return self.xs[2] }
}
func two(n: Int) { println("{n / 10}\\n{n % 10}") }
func by_iface(o: Last, f: func() -> Void) {
    println("{o.last()}")
    f()
    println("{o.last()}")
}
func by_view(o: View[Int], f: func() -> Void) {
    println("{o[2]}")
    f()
    println("{o[2]}")
}
'''

READ_ARRAY = {
    'view': 'by_view(x.view(), c)',
    'lent': 'by_view(x, c)',
    'slice': 'by_view(x.view().slice(0, 3), c)',
    'bound': 'val w = x.view()\n    println("{w[2]}")\n    c()\n    println("{w[2]}")',
    'index': 'println("{x[2]}")\n    c()\n    println("{x[2]}")',
    'loop': 'var k = 0\n    for e in x {\n        if k == 0 { c() }\n'
            '        if k == 2 { println("3\\n{e}") }\n        k = k + 1\n    }',
}
READ_ROW = {
    'view': 'by_view(x.xs.view(), c)',
    'method': 'two(x.twice(c))',
    'iface': 'by_iface(x, c)',
    'iface_val': 'val s: Last = x\n    by_iface(s, c)',
    'part': 'val y = x.xs\n    by_view(y.view(), c)',
}
ROW, ROW7 = 'Row([1, 2, 3], 1)', 'Row([7, 7, 7], 7)'

# type, value, value it is replaced with, reads
KINDS = {
    'array': ('[Int; 3]', '[1, 2, 3]', '[7, 7, 7]', READ_ARRAY),
    'bounded': ('[Int; <=3]', '[1, 2, 3]', '[7, 7, 7]', READ_ARRAY),
    'shorter': ('[Int; <=3]', '[1, 2, 3]', '[7]', READ_ARRAY),
    'plain': ('Pair', 'Pair(1, 3)', 'Pair(7, 7)',
              {'method': 'two(x.twice(c))', 'iface': 'by_iface(x, c)'}),
    'object': ('Row', ROW, ROW7, READ_ROW),
    'optional': ('[Int; <=3]?', '[1, 2, 3]', '[7, 7, 7]',
                 {'view': 'if x != null { by_view(x.view(), c) }'}),
    'to_null': ('[Int; 3]?', '[1, 2, 3]', 'null',
                {'view': 'if x != null { by_view(x.view(), c) }'}),
    'optional_object': ('Row?', ROW, ROW7,
                        {k: 'if x != null { ' + READ_ROW[k] + ' }' for k in ('view', 'method', 'iface')}),
    'tuple': ('([Int; 3], Int)', '([1, 2, 3], 1)', '([7, 7, 7], 7)',
              {'view': 'val (y, n) = x\n    by_view(y.view(), c)\n    if n != 1 { println("n") }'}),
    'rows': ('[Row; 2]', f'[{ROW}, {ROW}]', f'[{ROW7}, {ROW7}]',
             {'view': 'by_view(x[1].xs.view(), c)', 'method': 'two(x[1].twice(c))',
              'iface': 'by_iface(x[1], c)'}),
}

HOLDER = 'object Holder {{\n    var v: {T}\n    init(v: {T}) {{ self.v = v }}\n}}\n'
# declarations, statements before the copy, the place copied
SOURCES = {
    'global': ('var g: {T} = {I}\nfunc c() {{ g = {N} }}\n', '', 'g'),
    'field': (HOLDER + 'var g: Holder = Holder({I})\nfunc c() {{ g.v = {N} }}\n', '', 'g.v'),
    'element': ('var g: [{T}; 2] = [{I}, {I}]\nfunc c() {{ g[1] = {N} }}\n', '', 'g[1]'),
    'list': ('var g: [{T}] = [{I}, {I}]\nfunc c() {{ g[1] = {N} }}\n', '', 'g[1]'),
    'local': ('', 'var g: {T} = {I}\n    val c = func() {{ g = {N} }}\n    ', 'g'),
    'val': ('var g: {T} = {I}\nfunc c() {{ g = {N} }}\n', 'val z = g\n    ', 'z'),
    'shared': (HOLDER, 'val h = shared Holder({I})\n    val c = func() {{ h.v = {N} }}\n    ', 'h.v'),
    'heap': (HOLDER, 'val h = heap Holder({I})\n    val q = Ptr.of(h)\n'
                     '    val c = func() {{ q.v = {N} }}\n    ', 'h.v'),
    'pointer': (HOLDER + 'var g: Holder = Holder({I})\nfunc c() {{ g.v = {N} }}\n', 'p: *Holder', 'p.v'),
    'var_param': ('var g: {T} = {I}\nfunc c() {{ g = {N} }}\n', 'var p: {T}', 'p'),
}

G = 'var g: [Int; 3] = [1, 2, 3]\nfunc c() { g[2] = 7 }\n'
ROWS = 'var rows: [[Int; 3]] = [[1, 2, 3]]\nfunc c() { rows[0] = [7, 7, 7] }\n'
ENUM = ('enum Cell {\n    Full([Int; 3]),\n    Empty,\n}\nvar g: Cell = Cell.Full([1, 2, 3])\n'
        'func c() { g = Cell.Full([7, 7, 7]) }\n')
ROUTES = {
    'var': (G, 'var x = g\n    x[0] = 5\n    by_view(x.view(), c)'),
    'param': (G + 'func q(xs: [Int; 3]) { by_view(xs.view(), c) }\n', 'q(g)'),
    'returned': (G + 'func get() -> [Int; 3] { return g }\n', 'val x = get()\n    by_view(x.view(), c)'),
    'copy': (G, 'val x = g.copy()\n    by_view(x.view(), c)'),
    'copy_temporary': (G, 'by_view(g.copy().view(), c)'),
    'into_optional': (G, 'val x: [Int; 3]? = g\n    if x != null { by_view(x.view(), c) }'),
    'out_of_optional': ('var g: [Int; 3]? = [1, 2, 3]\nfunc c() { g = [7, 7, 7] }\n',
                        'val p = g\n    if p != null {\n        val x = p\n        by_view(x.view(), c)\n    }'),
    'out_of_view': (ROWS, 'val v = rows.view()\n    val x = v[0]\n    by_view(x.view(), c)'),
    'loop_variable': (ROWS, 'for e in rows {\n        val x = e\n        by_view(x.view(), c)\n    }'),
    'in_loop': (G, 'for i in range(1) {\n        val x = g\n        by_view(x.view(), c)\n    }'),
    'two_deep': ('var g: [[Int; 3]; 2] = [[1, 2, 3], [1, 2, 3]]\nfunc c() { g[1][2] = 7 }\n',
                 'val x = g\n    val y = x[1]\n    by_view(y.view(), c)'),
    'value_match': (G, 'val x = match g[0] {\n        1 -> g\n        else -> [0, 0, 0]\n    }\n'
                       '    by_view(x.view(), c)'),
    'enum': (ENUM, 'val x = g\n    match x {\n        Cell.Full(xs) -> { by_view(xs.view(), c) }\n'
                   '        Cell.Empty -> { println("empty") }\n    }'),
    'enum_payload': (ENUM, 'match g {\n        Cell.Full(xs) -> {\n            val y = xs\n'
                           '            by_view(y.view(), c)\n        }\n'
                           '        Cell.Empty -> { println("empty") }\n    }'),
    'lambda': (G, 'val x = g\n    val k = func() { by_view(x.view(), c) }\n    k()'),
    'task': (G, 'val x = g\n    val t = spawn("t") { by_view(x.view(), c) }\n    await t'),
}


def programs():
    for kind, (ty, init, new, reads) in KINDS.items():
        for source, (decls, before, place) in SOURCES.items():
            if kind == 'tuple' and source in ('element', 'list'):
                continue  # E0202: a list cannot hold tuples
            fill = {'T': ty, 'I': init, 'N': new}
            for read, code in reads.items():
                text = DECLS + decls.format(**fill)
                before_c = before.format(**fill)
                if source in ('pointer', 'var_param'):
                    text += f'func go({before_c}) {{\n    val x = {place}\n    {code}\n}}\n'
                    body = 'go(g)'
                else:
                    body = f'{before_c}val x = {place}\n    {code}'
                yield f'{kind}-{source}-{read}', text + f'func main() {{\n    {body}\n}}\n'
    for name, (decls, body) in ROUTES.items():
        yield f'route-{name}', DECLS + decls + f'func main() {{\n    {body}\n}}\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    args = ap.parse_args()
    ironc = os.path.abspath(args.ironc)
    work = tempfile.mkdtemp(prefix='copied_array_view_')

    def run(job):
        name, text = job
        d = os.path.join(work, name)
        os.mkdir(d)
        with open(os.path.join(d, 'p.iron'), 'w') as f:
            f.write(text)
        try:
            b = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], cwd=d, capture_output=True,
                               text=True, timeout=300)
            if b.returncode:
                return name, 'does not build: ' + (b.stdout + b.stderr)[:600]
            r = subprocess.run(['./p'], cwd=d, capture_output=True, text=True, timeout=120)
        except subprocess.TimeoutExpired:
            return name, 'timed out'
        shutil.rmtree(d, ignore_errors=True)
        if r.returncode or r.stdout != '3\n3\n':
            return name, f'exit {r.returncode}, printed {r.stdout!r} {r.stderr[:200]}'
        return name, None

    jobs = [p for p in programs() if args.only in p[0]]
    with ThreadPoolExecutor(args.jobs) as pool:
        bad = [(n, why) for n, why in pool.map(run, jobs) if why]
    shutil.rmtree(work, ignore_errors=True)
    for name, why in bad:
        print(f'FAIL {name}: {why}')
    print(f'{len(jobs)} programs, {len(bad)} failed')
    if bad or not jobs:
        sys.exit(1)
    print('copied_array_view_matrix OK')


main()
