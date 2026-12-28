#!/usr/bin/env python3
"""An assignment to a field inside an `init` ends the value the field held,
and the first store of a field of `self` ends nothing (#1758).

Every field assignment in an `init` was compiled as a first store: the old
value of a field of another object, and of a field of `self` stored twice,
was neither dropped nor freed.

For every kind of value a field may hold (VALUES), one program with the
ways an `init` stores a field of `self` (SELF) and one with the stores to a
field of something else (OTHER).

Each is accepted by --borrow-check=on, prints in the default build what the
stores say, a `drop` block of a replaced value included, and is clean under
valgrind: nothing lost, nothing freed twice, nothing read that was not
written.

Usage: init_store_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
"""

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PROGRAM = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Res {
    var id: Int
    var s: String
    init(i: Int) {
        self.id = i
        self.s = name(i)
    }
    drop { println("drop {self.id}") }
}
interface Act { readonly func id() -> Int }
object Small impl Act {
    var r: Res
    init(i: Int) { self.r = Res(i) }
    readonly func id() -> Int { return self.r.id }
}
object Large impl Act {
    var r: Res
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    var e: Int
    var f: Int
    var g: Int
    var h: Int
    init(i: Int) {
        self.r = Res(i)
        self.a = 1
        self.b = 2
        self.c = 3
        self.d = 4
        self.e = 5
        self.f = 6
        self.g = 7
        self.h = 8
    }
    readonly func id() -> Int { return self.r.id }
}
enum Has { One(Res), No }
func act(i: Int) -> Act {
    if i % 2 == 0 { return Large(i) }
    return Small(i)
}
func maybe(i: Int) -> Res? {
    if i < 0 { return null }
    return Res(i)
}
func pairs(i: Int) -> Map[String, String] {
    var m: Map[String, String] = Map[String, String]()
    m.put(name(i), name(i + 1))
    return m
}
func made(i: Int) -> @T {
    println("make {i}")
    return @V
}
@TOP
func main() {
@BODY
    println("end")
}
'''

# type, a value made from `i`, does it say when it is dropped
VALUES = {
    'object': ('Res', 'Res(i)', True),
    'string': ('String', 'name(i)', False),
    'list': ('[String]', '[name(i), name(i + 1)]', False),
    'list_object': ('[Res]', '[Res(i)]', True),
    'map': ('Map[String, String]', 'pairs(i)', False),
    'shared': ('shared Res', 'shared Res(i)', True),
    'shared_optional': ('shared Res?', 'shared Res(i)', True),
    'optional': ('Res?', 'maybe(i)', True),
    'optional_string': ('String?', 'name(i)', False),
    'interface': ('Act', 'act(i)', True),
    'enum': ('Has', 'Has.One(Res(i))', True),
    'tuple': ('(Res, Int)', '(Res(i), i)', True),
    'array': ('[Res; 1]', '[Res(i)]', True),
}

# The body of the `init` of an object with the one field `f`, called with
# `n`; what it stores, in order, for each `n` it is run with.
SELF = {
    'once': ('self.f = made(1)', {0: [1]}),
    'twice': ('self.f = made(1)\nself.f = made(2)', {0: [1, 2]}),
    'default_then_if': ('self.f = made(1)\nif n == 1 { self.f = made(2) }', {0: [1], 1: [1, 2]}),
    'if_then_store': ('if n == 1 { self.f = made(1) }\nself.f = made(2)', {0: [2], 1: [1, 2]}),
    'either': ('if n == 1 { self.f = made(1) } else { self.f = made(2) }', {0: [2], 1: [1]}),
    'either_then_store': ('if n == 1 { self.f = made(1) } else { self.f = made(2) }\nself.f = made(3)',
                          {0: [2, 3], 1: [1, 3]}),
    'elif': ('if n == 1 { self.f = made(1) } elif n == 2 { println("none") }\n'
             'if n == 2 { self.f = made(2) }\nself.f = made(3)',
             {0: [3], 1: [1, 3], 2: ['none', 2, 3]}),
    'store_then_loop': ('self.f = made(1)\nfor i in range(n) { self.f = made(i + 2) }',
                        {0: [1], 1: [1, 2], 2: [1, 2, 3]}),
    'loop_then_store': ('for i in range(n) { self.f = made(i + 1) }\nself.f = made(9)',
                        {0: [9], 1: [1, 9], 3: [1, 2, 3, 9]}),
    'while_with_exits': ('var i = 0\nwhile i < 4 {\ni += 1\nif i == n { continue }\n'
                         'if i == n + 2 { break }\nself.f = made(i)\n}\nself.f = made(9)',
                         {0: [1, 9], 1: [2, 9], 4: [1, 2, 3, 9]}),
    'nested_loops': ('for i in range(n) {\nfor j in range(2) {\nif j == 1 { self.f = made(i * 10 + j) }\n}\n}\n'
                     'self.f = made(9)', {0: [9], 2: [1, 11, 9]}),
    'match': ('match n {\n0 -> { self.f = made(1) }\n1 -> { println("none") }\nelse -> { self.f = made(2) }\n}\n'
              'self.f = made(3)', {0: [1, 3], 1: ['none', 3], 2: [2, 3]}),
    'deferred': ('defer { self.f = made(5) }\nself.f = made(1)\nif n == 1 { self.f = made(2) }',
                 {0: [1, 5], 1: [1, 2, 5]}),
}

OBJECT = '''object H {
    var f: @T
    var g: Int
    init(k: Int) {
        self.f = made(k)
        self.g = k
    }
}
'''
MAKER = 'object M {\n    var k: Int\n    init(@P) {\n        self.k = 1\n@S\n    }\n}\n'

# declarations, the statements of main; each stores made(1) and then, in an
# `init` of another object, made(2) and made(3)
OTHER = {
    'global': ('var g = H(1)\n' + MAKER.replace('@P', '').replace(
        '@S', 'g.f = made(2)\ng.f = made(3)'), 'val m = M()\ng.g = m.k'),
    'global_element': ('var g = [H(1)]\n' + MAKER.replace('@P', 'i: Int').replace(
        '@S', 'g[i].f = made(2)\ng[i].f = made(3)'), 'val m = M(0)\ng[0].g = m.k'),
    'var_param': (MAKER.replace('@P', 'var h: H').replace(
        '@S', 'h.f = made(2)\nh.f = made(3)'), 'var h = H(1)\nval m = M(h)\nh.g = m.k'),
    'view_param': (MAKER.replace('@P', 'v: ViewMut[H]').replace(
        '@S', 'v[0].f = made(2)\nv[0].f = made(3)'),
        'var hs = [H(1)]\nval m = M(hs.view_mut())\nhs[0].g = m.k'),
    'handle_param': (MAKER.replace('@P', 'h: shared H').replace(
        '@S', 'h.f = made(2)\nh.f = made(3)'), 'val h = shared H(1)\nval m = M(h)\nh.g = m.k'),
    'local': (MAKER.replace('@P', '').replace(
        '@S', 'var h = H(1)\nh.f = made(2)\nh.f = made(3)'), 'val m = M()'),
    'field_of_field': ('object M {\n    var h: H\n    init() {\nself.h = H(1)\n'
                       'self.h.f = made(2)\nself.h.f = made(3)\n}\n}', 'val m = M()'),
}


def lines_of(stores, says):
    """What storing `stores` in turn prints: a value is made, and then the
    one it replaces ends."""
    out, held = [], None
    for s in stores:
        if s == 'none':
            out.append(s)
            continue
        out.append(f'make {s}')
        if held is not None and says:
            out.append(f'drop {held}')
        held = s
    return out, held


def cells():
    """(name, source, the lines it prints): two programs for each value, the
    shapes of a field of `self` and the places outside it, each shape and
    each place under its name."""
    for value, (t, v, says) in VALUES.items():
        def fill(top, body, t=t, v=v):
            return (PROGRAM.replace('@TOP', top).replace('@BODY', body)
                    .replace('@T', t).replace('@V', v))
        tops, calls, lines = '', '', []
        for shape, (body, runs) in SELF.items():
            tops += f'object K_{shape} {{\n    var f: @T\n    init(n: Int) {{\n{body}\n}}\n}}\n'
            for n, stores in runs.items():
                calls += f'println("-- {shape} {n}")\nif true {{\nval k = K_{shape}({n})\nprintln("made")\n}}\n'
                out, held = lines_of(stores, says)
                lines += [f'-- {shape} {n}'] + out + ['made'] + ([f'drop {held}'] if says else [])
        yield f'{value}__self', fill(tops, calls), lines + ['end']
        tops, calls, lines, late = OBJECT, '', [], []
        for place, (top, body) in OTHER.items():
            tops += top.replace('object M', f'object M_{place}').replace('var g', f'var g_{place}')\
                       .replace('g.f', f'g_{place}.f').replace('g[i]', f'g_{place}[i]')
            body = body.replace('M(', f'M_{place}(').replace('g.g', f'g_{place}.g').replace('g[0]', f'g_{place}[0]')
            calls += f'println("-- {place}")\nif true {{\n{body}\nprintln("made")\n}}\n'
            out, held = lines_of([1, 2, 3], says)
            last = [f'drop {held}'] if says else []
            if place.startswith('global'):
                # (made before main starts, and ended after it)
                late = last + late
                out = out[1:]
                lines = ['make 1'] + lines + [f'-- {place}'] + out + ['made']
            else:
                lines += [f'-- {place}'] + out + (last if place == 'local' else []) + ['made'] \
                    + ([] if place == 'local' else last)
        yield f'{value}__other', fill(tops, calls), lines + ['end'] + late


def run_cell(job):
    ironc, work, name, source, lines = job
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(source)
    binary = os.path.join(work, name + '.bin')
    r = subprocess.run([ironc, 'check', '--borrow-check=on', path], capture_output=True, timeout=900)
    if r.returncode != 0:
        return name, 'check: ' + (r.stdout + r.stderr).decode(errors='replace')[-1500:]
    r = subprocess.run([ironc, 'build', path, '-o', binary], capture_output=True, timeout=900)
    if r.returncode != 0:
        return name, 'build: ' + (r.stdout + r.stderr).decode(errors='replace')[-1500:]
    command = [binary]
    if shutil.which('valgrind'):
        command = ['valgrind', '-q', '--leak-check=full', '--error-exitcode=77', binary]
    r = subprocess.run(command, capture_output=True, timeout=600)
    os.remove(binary)
    got = r.stdout.decode(errors='replace').splitlines()
    if got != lines:
        at = next((i for i, (g, w) in enumerate(zip(got, lines)) if g != w), min(len(got), len(lines)))
        return name, f'exit {r.returncode}, line {at + 1}: prints {got[max(0, at - 4):at + 3]}\n' \
                     f'expected {lines[max(0, at - 4):at + 3]}\n' + r.stderr.decode(errors='replace')[-1500:]
    if r.returncode != 0:
        return name, f'exit {r.returncode}\n' + r.stderr.decode(errors='replace')[-1500:]
    return name, None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=2)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep', default='')
    a = ap.parse_args()
    work = a.keep or tempfile.mkdtemp(prefix='init_store_')
    os.makedirs(work, exist_ok=True)
    jobs = [(a.ironc, work, name, source, lines) for name, source, lines in cells() if a.only in name]
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for name, detail in ex.map(run_cell, jobs):
            if detail:
                failures.append(name)
                print(f'FAIL {name}: {detail}\n')
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    if failures or not jobs:
        print(f'init_store_matrix: {len(failures)} failures in {len(jobs)} programs')
        return 1
    note = '' if shutil.which('valgrind') else ', no valgrind'
    print(f'init_store_matrix OK ({len(jobs)} programs{note})')
    return 0


if __name__ == '__main__':
    sys.exit(main())
