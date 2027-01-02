#!/usr/bin/env python3
"""A `val` has storage of its own, whatever it is a copy of (#4322).

A `val` was bound to the value it was made from, with no storage. A pointer
to `val b = a` was equal to one to `a`; and where the value was the read of a
place (a field, a global, a captured variable, a `var`), each pointer made of
the `val` was the address of another temporary, so two pointers to one `val`
were not equal.

Cells: the type of the value (T) by where the two names come from (`shapes`),
with the pointers made in the call and kept. For each, the two names are
apart, each is equal to itself, and both read the value they were given,
after every `var` the value came from is given another one. One program holds
all cells; it is built with the checker on, strict and off, and without the
optimizer.

Usage: copies.py IRONC WORK_DIR [-j N]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

PRE = '''object P {
    var x: Int
    init(x: Int) { self.x = x }
}
object W {
    var p: P
    var k: Int
    init(x: Int) { self.p = P(x)  self.k = x }
}
object A {
    var a: [P; 2]
    init(x: Int) { self.a = [P(x), P(x)] }
}
object S {
    var s: String
    init(x: Int) { self.s = "s{x}" }
}
enum E {
    Has(P),
    No,
}
func mk(x: Int) -> P { return P(x) }
func mo(x: Int) -> P? { if x > 99 { return null }  return P(x) }
func pass[T](t: T) -> T { return t }
func first(e: E) -> Int {
    match e {
        E.Has(p) -> { return p.x }
        E.No -> { return 0 }
    }
}
func second(t: (Int, P)) -> Int {
    val (k, p) = t
    return k + p.x
}
func inside(o: P?) -> Int { if o != null { return o.x }  return 0 }
'''
# name: type, the value, another one, whether `v` holds the first
T = {
    'P': ('P', 'P(1)', 'P(9)', 'v.x == 1'),
    'Call': ('P', 'mk(1)', 'mk(9)', 'v.x == 1'),
    'W': ('W', 'W(1)', 'W(9)', 'v.p.x + v.k == 2'),
    'A': ('A', 'A(1)', 'A(9)', 'v.a[1].x == 1'),
    'S': ('S', 'S(1)', 'S(9)', 'v.s == "s1"'),
    'Int': ('Int', '41', '9', 'v == 41'),
    'Float': ('Float', '1.5', '9.5', 'v == 1.5'),
    'Bool': ('Bool', 'true', 'false', 'v'),
    'Str': ('String', '"a"', '"b"', 'v == "a"'),
    'Tup': ('(Int, P)', '(1, P(2))', '(9, P(9))', 'second(v) == 3'),
    'Arr': ('[P; 2]', '[P(1), P(2)]', '[P(9), P(9)]', 'v[1].x == 2'),
    'Enum': ('E', 'E.Has(P(1))', 'E.No', 'first(v) == 1'),
    'Opt': ('P?', 'mo(1)', 'mo(9)', 'inside(v) == 1'),
}

# (Only the fields of an object can be read through a pointer: the others are
# read by their names.)
OBJECTS = ('P', 'Call', 'W', 'A', 'S')


def shapes(t):
    """(name, lines, one name, the other, written after the copies); `OUT`
    is where the pointers are made, at the end when it is not there."""
    ty, v, w, _ = T[t]
    a = f'val a: {ty} = {v}'
    var = f'var v: {ty} = {v}'
    hold = f'val h = H{t}({v})'
    change = [f'v = {w}']
    yield 'copy', [a, 'val b = a'], 'a', 'b'
    yield 'chain', [a, 'val c = a', 'val b = c'], 'a', 'b'
    yield 'chain_end', [a, 'val c = a', 'val b = c'], 'c', 'b'
    yield 'siblings', [a, 'val c = a', 'val b = a'], 'c', 'b'
    yield 'paren', [a, 'val b = (a)'], 'a', 'b'
    yield 'of_var', [var, 'val b = v'] + change + [f'val a: {ty} = {v}'], 'v', 'b'
    yield 'of_val_of_var', [var, 'val a = v', 'val b = a'] + change, 'a', 'b'
    yield 'two_of_var', [var, 'val a = v', 'val b = v'] + change, 'a', 'b'
    yield 'var_of_val', [a, 'var b = a', f'if i > 5 {{ b = {w} }}'], 'a', 'b'
    yield 'parts', [f'val z: {ty} = {v}', 'val (a, b) = (z, z)'], 'a', 'b'
    yield 'part', [a, 'val (b, c) = (a, 1)'], 'a', 'b'
    yield 'generic', [a, 'val b = pass(a)'], 'a', 'b'
    yield 'dot_copy', [a, 'val b = a.copy()'], 'a', 'b'
    yield 'parameter', ['val b = a'], 'a', 'b'
    yield 'if', [a, 'if i == 0 {', '    val b = a', '    OUT', '}'], 'a', 'b'
    yield 'in_lambda', [a, 'val fx = func() {', '    val b = a', '    OUT', '}', 'fx()'], 'a', 'b'
    yield 'captured', [a, 'val b = a', 'val fx = func() {', '    OUT', '}', 'fx()'], 'a', 'b'
    yield 'loop', [a, 'for j in range(2) {', '    val b = a', '    OUT', '}'], 'a', 'b'
    if t != 'Tup':      # (a list cannot hold tuples)
        yield 'for', [f'val z: {ty} = {v}', 'val l = [z]', 'for a in l {', '    val b = a', '    OUT', '}'], 'a', 'b'
    yield 'global', [f'val b = G{t}'], f'G{t}', 'b'
    yield 'two_of_global', [f'val a = G{t}', f'val b = G{t}'], 'a', 'b'
    yield 'global_of_global', [], f'G{t}', f'K{t}'
    yield 'field', [hold, 'val b = h.f'], 'h.f', 'b'
    yield 'two_of_field', [hold, 'val a = h.f', 'val b = h.f'], 'a', 'b'
    yield 'holder', [hold, 'val b = h'], 'h.f', 'b.f'
    yield 'payload', [f'val e = O{t}.Has({v})', 'match e {', f'    O{t}.Has(a) -> {{', '        val b = a',
                      '        OUT', '    }', f'    O{t}.No -> {{}}', '}'], 'a', 'b'


def program():
    out, calls, lines = [PRE], [], 0
    for t, (ty, v, _, test) in T.items():
        out.append(f'''func same{t}(a: *{ty}, b: *{ty}) -> Bool {{ return a == b }}
func at{t}({"v: *" if t in OBJECTS else "v: "}{ty}) -> Bool {{ return {test} }}
object H{t} {{
    var f: {ty}
    init(f: {ty}) {{ self.f = f }}
}}
enum O{t} {{
    Has({ty}),
    No,
}}
val G{t}: {ty} = {v}
val K{t} = G{t}''')
        for name, pre, x, y in shapes(t):
            cell = f'{name}.{t}'
            # (`v` is given another value before the pointers are made.)
            kept = 'q' if t in OBJECTS else y
            reads = f'{{at{t}({y})}}' if x == 'v' else f'{{at{t}({x}) and at{t}({y})}}'
            uses = [f'println("{cell} call {{same{t}({x}, {y})}} {{same{t}({y}, {y})}} {{same{t}({x}, {x})}} {reads}")',
                    f'val p: *{ty} = {x}', f'val q: *{ty} = {y}',
                    f'println("{cell} kept {{p == q}} {{same{t}(q, {y})}} {{same{t}(p, {x})}} {{at{t}({kept})}}")']
            body = []
            for l in pre if any(l.strip() == 'OUT' for l in pre) else pre + ['OUT']:
                body += [l.replace('OUT', u) for u in uses] if l.strip() == 'OUT' else [l]
            lines += 4 if name == 'loop' else 2
            given = name == 'parameter'
            out.append('\n'.join([f'func f{len(calls)}({f"a: {ty}, " if given else ""}i: Int) {{'] +
                                 ['    ' + l for l in body] + ['}']))
            calls.append(f'    f{len(calls)}({v + ", " if given else ""}0)')
    return '\n'.join(out + ['func main() {'] + calls + ['}']) + '\n', lines


MODES = {'on': [], 'strict': ['--borrow-check=strict'], 'off': ['--borrow-check=off'],
         'plain': ['--borrow-check=off', '--no-optimize']}


def run(ironc, work, mode, text, want):
    d = os.path.join(work, mode)
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, 'copies.iron')
    with open(src, 'w') as f:
        f.write(text)
    b = subprocess.run([ironc, 'build'] + MODES[mode] + [src, '-o', os.path.join(d, 'copies')],
                       cwd=d, capture_output=True, text=True)
    if b.returncode:
        return [f'{mode}: does not build: {(b.stdout + b.stderr)[:2000]}']
    r = subprocess.run([os.path.join(d, 'copies')], capture_output=True, text=True)
    lines = r.stdout.splitlines()
    bad = [f'{mode}: {l}' for l in lines if l.split(' ', 2)[2:] != ['false true true true']]
    if r.returncode or len(lines) != want:
        bad.append(f'{mode}: exit {r.returncode}, {len(lines)} lines, expected {want}: {r.stderr[:500]}')
    return bad


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    jobs = int(sys.argv[sys.argv.index('-j') + 1]) if '-j' in sys.argv else 4
    text, want = program()
    with ThreadPoolExecutor(jobs) as ex:
        bad = [b for r in ex.map(lambda m: run(ironc, work, m, text, want), MODES) for b in r]
    for b in bad[:40]:
        print('FAIL', b)
    print(f'val_copies {"FAILED" if bad else "OK"}: {want} lines in {len(MODES)} modes, {len(bad)} wrong')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
