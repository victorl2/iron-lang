#!/usr/bin/env python3
"""A place written under one name is read under another (#4027).

A `var` parameter is the caller's place (manual 5.2). When the caller lends a
global, a field of one or an element of a global list, and the callee writes
that global by its own name too, both names are one place. The passes that
know what a slot holds from the last store to it did not see a write under
the other name:

  store-load elimination  the value stored under one name was read after a
                          write under the other: a wrong result
  bounds-check elimination  `xs[i]` was not checked again after `i` changed:
                          a read outside the list
  strength reduction      a loop counter was taken to change by its step alone

Every kind of value by every way the place is in the global (KINDS x WAYS),
each in both orders, under a condition, in a loop and with `+=`; then the
programs of ALONE, some of them with two parameters that are one place, which
only a build without the borrow checker accepts. Every program is built with
the default optimization of the LIR and with --no-optimize and must print what
follows from the two names being one place.

Usage: shared_place_matrix.py IRONC [--jobs N]
"""
import argparse, collections, concurrent.futures, os, subprocess, sys, tempfile

# type, the four values a program stores, how one is printed, what is printed
KINDS = {
    'Int': ('Int', ['1', '2', '3', '4'], 'X', ['1', '2', '3', '4']),
    'Int32': ('Int32', ['Int32(1)', 'Int32(2)', 'Int32(3)', 'Int32(4)'], 'X', ['1', '2', '3', '4']),
    'Float': ('Float', ['1.5', '2.5', '3.5', '4.5'], 'X', ['1.5', '2.5', '3.5', '4.5']),
    'Bool': ('Bool', ['false', 'true', 'false', 'true'], 'X', ['false', 'true', 'false', 'true']),
    'String': ('String', ['"a"', '"b"', '"c"', '"d"'], 'X', ['a', 'b', 'c', 'd']),
    'Optional': ('Int?', ['1', '2', 'null', '4'], 'opt(X)', ['1', '2', '-1', '4']),
    'Enum': ('Color', ['Color.Red', 'Color.Green', 'Color.Blue', 'Color.Red'], 'num(X)', ['1', '2', '3', '1']),
    'Object': ('P', ['P(1)', 'P(2)', 'P(3)', 'P(4)'], 'X.n', ['1', '2', '3', '4']),
    'List': ('[Int]', ['[1]', '[2]', '[3]', '[4]'], 'X[0]', ['1', '2', '3', '4']),
}
WAYS = ['global', 'field', 'nested', 'element', 'list_field', 'element_field', 'handle', 'whole', 'whole_element']

PRELUDE = '''enum Color { Red, Green, Blue }
func num(c: Color) -> Int {
    match c {
        Color.Red -> { return 1 }
        Color.Green -> { return 2 }
        Color.Blue -> { return 3 }
    }
}
func opt(v: Int?) -> Int {
    if v != null { return v }
    return -1
}
object P {
    var n: Int
    init(n: Int) { self.n = n }
}
'''


def holder(name, field, typ, copy):
    return f'object {name} {{\n    var {field}: {typ}\n    init({field}: {typ}) {{ self.{field} = {field}{copy} }}\n}}\n'


def program(kind, way):
    """The program and what it prints."""
    typ, v, show, out = KINDS[kind]
    copy = '.copy()' if kind == 'List' else ''
    o = holder('O', 'x', typ, copy)
    decl, place = {
        'global': (f'var G: {typ} = {v[0]}\n', 'G'),
        'field': (o + f'var G = O({v[0]})\n', 'G.x'),
        'nested': (o + holder('Q', 'o', 'O', '.copy()' if copy else '') + f'var G = Q(O({v[0]}))\n', 'G.o.x'),
        'element': (f'var G: [{typ}] = [{v[0]}]\n', 'G[0]'),
        'list_field': (holder('O', 'x', f'[{typ}]', '.copy()') + f'var G = O([{v[0]}])\n', 'G.x[0]'),
        'element_field': (o + f'var G = [O({v[0]})]\n', 'G[0].x'),
        'handle': (o + f'var G = shared O({v[0]})\n', 'G.x'),
        'whole': (o + f'var G = O({v[0]})\n', 'G.x'),
        'whole_element': (o + f'var G = [O({v[0]})]\n', 'G[0].x'),
    }[way]

    def write(e):
        return {'whole': f'G = O({e})', 'whole_element': f'G[0] = O({e})'}.get(way, f'{place} = {e}')

    def shown(e):
        return '{' + show.replace('X', e) + '}'

    body = f'''func first(var a: {typ}) {{
    a = {v[1]}
    {write(v[2])}
    println("first {shown('a')} {shown(place)}")
}}
func second(var a: {typ}) {{
    {write(v[1])}
    a = {v[2]}
    println("second {shown(place)} {shown('a')}")
}}
func branch(var a: {typ}, c: Bool) {{
    a = {v[1]}
    if c {{ {write(v[2])} }}
    println("branch {shown('a')}")
    a = {v[3]}
    val t = {place}{copy}
    {write(v[1])}
    val u = a{copy}
    println("branch {shown('t')} {shown('u')}")
}}
func loop(var a: {typ}) {{
    for i in range(2) {{
        a = {v[1]}
        {write(v[2])}
        val t = a{copy}
        a = {v[3]}
        val u = {place}{copy}
        println("loop {{i}} {shown('t')} {shown('u')}")
    }}
}}
'''
    main = f'    first({place})\n    second({place})\n    branch({place}, true)\n    loop({place})\n'
    want = [f'first {out[2]} {out[2]}', f'second {out[2]} {out[2]}', f'branch {out[2]}', f'branch {out[3]} {out[1]}',
            f'loop 0 {out[2]} {out[3]}', f'loop 1 {out[2]} {out[3]}']
    if kind in ('Int', 'Int32', 'Float'):
        two = {'Int': '2', 'Int32': 'Int32(2)', 'Float': '2.0'}[kind]
        body += f'''func compound(var a: {typ}) {{
    a += {v[0]}
    {write(f'{place} * {two}')}
    a += {v[1]}
    println("compound {shown('a')} {shown(place)}")
}}
'''
        main += f'    compound({place})\n'
        end = '14.5' if kind == 'Float' else '12'
        want.append(f'compound {end} {end}')
    return PRELUDE + decl + body + 'func main() {\n' + main + '}\n', '\n'.join(want) + '\n'


OUT = 'iron: index out of bounds'
INDEXED = 'func main() {\n    val xs = [1, 2, 3]\n    println("{f(xs, PLACE)}")\n}\n'

# name -> (program, what it prints or the message it stops with, borrow checker)
ALONE = {
    'index_by_parameter': ('''var N = 0
func f(xs: [Int], var i: Int) -> Int {
    val a = xs[i]
    N = 5000
    return a + xs[i]
}
''' + INDEXED.replace('PLACE', 'N'), OUT, 'on'),
    'index_by_global': ('''var N = 0
func f(xs: [Int], var i: Int) -> Int {
    val a = xs[N]
    i = 5000
    return a + xs[N]
}
''' + INDEXED.replace('PLACE', 'N'), OUT, 'on'),
    'index_by_element': ('''var N = [0]
func f(xs: [Int], var i: Int) -> Int {
    val a = xs[i]
    N[0] = 5000
    return a + xs[i]
}
''' + INDEXED.replace('PLACE', 'N[0]'), OUT, 'on'),
    'index_in_loop': ('''var N = 0
func f(xs: [Int], var i: Int) -> Int {
    var s = 0
    var k = 0
    while xs[i] > 0 and k < 3 {
        s += xs[i]
        N = 5000 * (k + 1)
        k += 1
    }
    return s
}
''' + INDEXED.replace('PLACE', 'N'), OUT, 'on'),
    'limit_of_loop': ('''var N = 3
func f(xs: [Int], var n: Int) -> Int {
    var i = 0
    var s = 0
    while i < n {
        s += xs[i]
        N = 4000
        i += 1
    }
    return s
}
''' + INDEXED.replace('PLACE', 'N'), OUT, 'on'),
    'list_replaced': ('''var L = [1, 2, 3]
func f(var a: [Int], i: Int) -> Int {
    val x = a[i]
    L = [9]
    return x + a[i]
}
func main() { println("{f(L, 2)}") }
''', OUT, 'on'),
    'counter_is_parameter': ('''var N = 0
func f(var a: Int) -> Int {
    var s = 0
    a = 0
    while a < 20 {
        s += a * 3
        if s > 5 { N = N + 5 }
        a += 1
    }
    return s
}
func main() { println("{f(N)}") }
''', '75\n', 'on'),
    'counter_is_global': ('''var N = 0
func bump() { if N > 3 { N = N + 5 } }
func f() -> Int {
    var s = 0
    N = 0
    while N < 40 {
        s += N * 3
        bump()
        N += 1
    }
    return s
}
func main() { println("{f()}") }
''', '360\n', 'on'),
    'two_parameters': ('''func f(var a: Int, var b: Int) {
    a = 1
    b = 2
    println("{a}")
    a = 3
    println("{b}")
}
func main() {
    var x = 0
    f(x, x)
}
''', '2\n3\n', 'off'),
    'receiver': ('''object C {
    var n: Int
    init(n: Int) { self.n = n }
    func both(var a: Int) {
        a = 1
        self.n = 2
        println("{a}")
        a = 4
        println("{self.n}")
    }
}
func main() {
    var c = C(0)
    c.both(c.n)
}
''', '2\n4\n', 'off'),
    'unchecked_pointer': ('''object C {
    var n: Int
    init(n: Int) { self.n = n }
}
var G = C(0)
func f(var a: Int) {
    val p = Ptr.of(G)
    a = 5
    p.n = 9
    println("{a}")
}
func main() { f(G.n) }
''', '9\n', 'off'),
}


def run(cmd, **kw):
    return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120, **kw)


def check(ironc, top, name, source, want, borrow, mode):
    where = os.path.join(top, f'{name}{mode}')
    os.makedirs(where)
    with open(os.path.join(where, 'p.iron'), 'w') as f:
        f.write(source)
    built = run([ironc, 'build', '--dev', f'--borrow-check={borrow}', *([mode] if mode else []), 'p.iron', '-o', 'p.out'],
                cwd=where)
    if built.returncode:
        return f'does not build: {(built.stdout + built.stderr)[:800]}'
    ran = run([os.path.join(where, 'p.out')])
    if want == OUT:
        ok = ran.returncode != 0 and ran.stderr.startswith(OUT)
    else:
        ok = ran.returncode == 0 and ran.stdout == want
    return None if ok else f'exit {ran.returncode}, printed\n{ran.stdout}{ran.stderr[:300]}expected\n{want}'


def main():
    args = argparse.ArgumentParser()
    args.add_argument('ironc')
    args.add_argument('--jobs', type=int, default=4)
    opts = args.parse_args()
    ironc = os.path.abspath(opts.ironc)
    cells = [(f'{k}-{w}', *program(k, w), 'on') for k in KINDS for w in WAYS]
    cells += [(n, *c) for n, c in ALONE.items()]
    count = collections.Counter()
    with tempfile.TemporaryDirectory(prefix='iron-shared-place-') as top, \
            concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
        jobs = {(c[0], m): pool.submit(check, ironc, top, *c, m) for c in cells for m in ('', '--no-optimize')}
        for (name, mode), job in jobs.items():
            wrong = job.result()
            count['wrong' if wrong else 'right'] += 1
            if wrong:
                print(f'FAIL {name} {mode or "(default)"}: {wrong}')
    print(f'{len(cells)} programs, {count["right"]} builds right, {count["wrong"]} wrong')
    return 1 if count['wrong'] else 0


if __name__ == '__main__':
    sys.exit(main())
