#!/usr/bin/env python3
"""A view a function takes of an array parameter whose elements are, or hold,
an object declared `nocopy` is a view of the caller's array (#3111).

Such an array was given to the function as a copy of its bytes under a guard
(#2420), and the view the function handed out was a view of that copy: what
the caller changed after the call was not in it. The function is now given
the caller's place, as for every other array (#2781), and reads the copy it
makes on entry.

Two sets of programs, each for `[E; 2]` and `[E; <=4]`:

  after   the array is changed after the call, while the view is read: kinds
          of element by ways of calling. The view shows the change.
  during  the array is changed while the call runs: places the array lies in
          by kinds of change by ways of calling. A change of the `nocopy`
          object stops the program or is E0377, the parameter never reads it
          as it was in silence; a plain number beside it reads as it was in
          the parameter and as it is in the view.

Usage: matrix.py IRONC [--sample K/N] [--memcheck] [--jobs J] [--keep DIR]
"""
import argparse
import concurrent.futures as cf
import os
import re
import shutil
import subprocess
import sys
import tempfile

TEXT = '"text number {i} long enough for the heap"'
CONN = ('nocopy object C {\n    var n: Int\n    var s: String\n'
        '    init(i: Int) {\n        self.n = i\n        self.s = ' + TEXT + '\n    }\n'
        '    func set(k: Int) { self.n = k }\n}\n')
DROPS = ('object E {\n    var n: Int\n    var s: String\n'
         '    init(i: Int) {\n        self.n = i\n        self.s = ' + TEXT + '\n    }\n'
         '    func set(k: Int) { self.n = k }\n    drop { println("drop {self.n}") }\n}\n')
# name: declarations, element type, a new element, a change of A[0], a read of A[0]
KINDS = {
    'nocopy': (CONN, 'C', 'C({})', 'A[0].set(9)', 'A[0].n'),
    'holder': (CONN + 'object E {\n    var c: C\n    init(i: Int) { self.c = C(i) }\n}\n',
               'E', 'E({})', 'A[0].c.set(9)', 'A[0].c.n'),
    'drops': (DROPS, 'E', 'E({})', 'A[0].set(9)', 'A[0].n'),
    'nocopy_drops': ('nocopy ' + DROPS, 'E', 'E({})', 'A[0].set(9)', 'A[0].n'),
    'lock': ('object E {\n    var m: Mutex[Int]\n    var n: Int\n'
             '    init(i: Int) {\n        self.m = Mutex[Int](i)\n        self.n = i\n    }\n}\n',
             'E', 'E({})', 'A[0].n = 9', 'A[0].n'),
    'iface': (CONN + 'interface S {\n    readonly func v() -> Int\n    func st(k: Int)\n}\n'
              'object A1 impl S {\n    var c: C\n    init(i: Int) { self.c = C(i) }\n'
              '    readonly func v() -> Int { return self.c.n }\n    func st(k: Int) { self.c.n = k }\n}\n'
              'object B1 impl S {\n    var n: Int\n    init(i: Int) { self.n = i }\n'
              '    readonly func v() -> Int { return self.n }\n    func st(k: Int) { self.n = k }\n}\n'
              'func mk(i: Int) -> S {\n    if i == 77 { return B1(i) }\n    return A1(i)\n}\n',
              'S', 'mk({})', 'A[0].st(9)', 'A[0].v()'),
}
TAIL = 'func tail(v: ARR) -> View[ELEM] { return v.view() }\n'
SHOW = '    println("{run(func() { change() }, CALL)}")\n'
# name: declarations, body of main, lines printed (drops left out)
AFTER = {
    'name': (TAIL, SHOW.replace('CALL', 'tail(gl[0].xs)'), ['9']),
    'slice': ('func tail(v: ARR) -> View[ELEM] {\n    val w = v.view()\n    return w.slice(0, 1)\n}\n',
              SHOW.replace('CALL', 'tail(gl[0].xs)'), ['9']),
    'chain': (TAIL + 'func outer(v: ARR) -> View[ELEM] { return tail(v) }\n',
              SHOW.replace('CALL', 'outer(gl[0].xs)'), ['9']),
    'lent': ('func pass(v: View[ELEM]) -> View[ELEM] { return v }\n'
             'func tail(v: ARR) -> View[ELEM] { return pass(v) }\n',
             SHOW.replace('CALL', 'tail(gl[0].xs)'), ['9']),
    'method': ('object W {\n    val k: Int\n    readonly func tail(v: ARR) -> View[ELEM] { return v.view() }\n}\n',
               '    val w = W(1)\n' + SHOW.replace('CALL', 'w.tail(gl[0].xs)'), ['9']),
    'interface': ('interface Win {\n    readonly func tail(v: ARR) -> View[ELEM]\n}\n'
                  'object W impl Win {\n    val k: Int\n'
                  '    readonly func tail(v: ARR) -> View[ELEM] { return v.view() }\n}\n'
                  'object W2 impl Win {\n    val k: String\n'
                  '    readonly func tail(v: ARR) -> View[ELEM] { return v.view().slice(1, 2) }\n}\n',
                  '    val w: [Win] = [W(1), W2("x")]\n' + SHOW.replace('CALL', 'w[0].tail(gl[0].xs)'), ['9']),
    'out_view': ('func into(v: ARR, var out: View[ELEM]) { out = v.view() }\n',
                 '    val lo: ARR = [NEW5, NEW6]\n    var w = lo.view()\n    into(gl[0].xs, w)\n'
                 + SHOW.replace('CALL', 'w'), ['9']),
    'loop': (TAIL, '    for x in tail(gl[0].xs) { println("round") }\n' + SHOW.replace('CALL', 'tail(gl[0].xs)'),
             ['round', 'round', '9']),
    'captured': (TAIL, '    var lo: ARR = [NEW1, NEW2]\n    val go = func() -> Int {\n'
                 '        val w = tail(lo)\n        return READ_w\n    }\n    CHANGE_lo\n    println("{go()}")\n', ['9']),
}

PLACES = {  # declaration of `g`, the array, the list it is in, the array as the change names it
    'global': ('var g: ARR = [H(1), H(2)]', 'g', None),
    'row': ('var g: [R] = [R(1), R(3)]', 'g[0].xs', 'g'),
    'element': ('var g: [ARR] = [[H(1), H(2)], [H(3), H(4)]]', 'g[0]', None),
    'array_of_arrays': ('var g: [ARR; 2] = [[H(1), H(2)], [H(3), H(4)]]', 'g[0]', None),
    'bounded_row': ('var g: [R; <=4] = [R(1), R(3)]', 'g[0].xs', 'g'),
    'columns': ('var g: [R, layout: soa] = [R(1), R(3)]', 'g[0].xs', 'g'),
    'columns_call': ('var g: [R, layout: soa] = [R(1), R(3)]', 'g[one()].xs', 'g'),
    'nested': ('var g: L = L()', 'g.rs[0].xs', 'g.rs'),
    'nested_call': ('var g: [L] = [L(), L()]', 'g[one()].rs[one()].xs', 'g[0].rs'),
    'list_in_columns': ('var g: [L, layout: soa] = [L(), L()]', 'g[0].rs[0].xs', 'g[0].rs'),
}
CHANGES = {
    'method': '{A}[0].c.set(9)', 'object_number': '{A}[0].c.n = 9', 'number': '{A}[0].m = 9',
    'element': '{A}[0] = H(9)', 'grow': '{L}.push(R(7))', 'none': 'val z = one()',
}
ROWS = CONN + '''object H {
    var c: C
    var m: Int
    init(i: Int) {
        self.c = C(i)
        self.m = i
    }
}
object R {
    var xs: ARR
    init(i: Int) { self.xs = [H(i), H(i + 1)] }
}
object L {
    var rs: [R]
    init() { self.rs = [R(1), R(3)] }
}
func one() -> Int { return 0 }
'''
IN = '    println("in {v[0].c.n} {v[0].m}")\n'
FN = 'f: func() -> Void'
RUNS = 'func() { change() }'
DURING = {  # declarations, statements that leave the view in `w`
    'function_value': (f'func tail(v: ARR, {FN}) -> View[H] {{\n    f()\n{IN}    return v.view()\n}}\n',
                       f'    val w = tail(PLACE, {RUNS})\n'),
    'by_name': (f'func tail(v: ARR) -> View[H] {{\n    change()\n{IN}    return v.view()\n}}\n',
                '    val w = tail(PLACE)\n'),
    'method': (f'object W {{\n    val k: Int\n    func tail(v: ARR, {FN}) -> View[H] {{\n    f()\n{IN}'
               '    return v.view()\n    }\n}\n',
               f'    var o = W(1)\n    val w = o.tail(PLACE, {RUNS})\n'),
    'interface': (f'interface Win {{\n    func tail(v: ARR, {FN}) -> View[H]\n}}\n'
                  f'object W impl Win {{\n    val k: Int\n    func tail(v: ARR, {FN}) -> View[H] {{\n    f()\n{IN}'
                  '    return v.view()\n    }\n}\n'
                  f'object W2 impl Win {{\n    val k: String\n    func tail(v: ARR, {FN}) -> View[H] {{ return v.view() }}\n}}\n',
                  f'    var o: [Win] = [W(1), W2("x")]\n    val w = o[0].tail(PLACE, {RUNS})\n'),
    'handed_on': (f'func use(v: ARR, {FN}) -> Int {{\n    f()\n    return v[0].c.n\n}}\n'
                  f'func inner(v: ARR, {FN}) -> View[H] {{\n    println("in {{use(v, f)}} {{v[0].m}}")\n    return v.view()\n}}\n'
                  f'func tail(v: ARR, {FN}) -> View[H] {{ return inner(v, f) }}\n',
                  f'    val w = tail(PLACE, {RUNS})\n'),
    'out_view': (f'func tail(v: ARR, {FN}, var o: View[H]) {{\n    f()\n{IN}    o = v.view()\n}}\n',
                 f'    val lo: ARR = [H(5), H(6)]\n    var w = lo.view()\n    tail(PLACE, {RUNS}, w)\n'),
    'later_operand': (f'func did({FN}) -> Int {{\n    f()\n    return 0\n}}\n'
                      f'func tail(v: ARR, k: Int) -> View[H] {{\n{IN}    return v.view()\n}}\n',
                      f'    val w = tail(PLACE, did({RUNS}))\n'),
}
STOP = 'an object that is in use was changed'
# What each change may end in: STOP, E0377, or the lines printed.
WANT = {
    'method': ['stop', 'E0377'], 'object_number': ['stop', 'E0377'], 'element': ['stop', 'E0377'],
    'number': [['in 1 1', '1 9'], 'E0377'], 'grow': ['E0377'], 'none': [['in 1 1', '1 1']],
}


def sized(text, elem, bounded):
    return text.replace('ARR', f'[{elem}; <=4]' if bounded else f'[{elem}; 2]')


def after_program(kind, way, bounded):
    decls, elem, new, change, read = KINDS[kind]
    more, body, want = AFTER[way]
    src = decls
    src += f'object R {{\n    var xs: ARR\n    init(i: Int) {{ self.xs = [{new.format("i")}, {new.format("i + 1")}] }}\n}}\n'
    src += 'var gl: [R] = [R(1), R(3)]\n'
    src += f'func change() {{ {change.replace("A[", "gl[0].xs[")} }}\n'
    src += f'func run({FN}, v: View[ELEM]) -> Int {{\n    f()\n    return {read.replace("A[", "v[")}\n}}\n'
    src += more + 'func main() {\n' + body + '}\n'
    src = re.sub(r'NEW(\d)', lambda m: new.format(m.group(1)), src)
    src = src.replace('CHANGE_lo', change.replace('A[', 'lo[')).replace('READ_w', read.replace('A[', 'w['))
    return sized(src, elem, bounded).replace('ELEM', elem), [want]


def during_program(place, change, way, bounded):
    decl, where, holder = PLACES[place]
    if change == 'grow' and not holder:
        return None
    more, body = DURING[way]
    written = CHANGES[change].replace('{A}', where.replace('one()', '0')).replace('{L}', holder or '')
    src = ROWS + decl + '\n' + f'func change() {{ {written} }}\n' + more
    src += 'func main() {\n' + body.replace('PLACE', where) + '    println("{w[0].c.n} {w[0].m}")\n}\n'
    want = list(WANT[change])
    # A function value given to a later operand may change any global (#1540).
    if change == 'none' and way == 'later_operand':
        want = ['E0377']
    return sized(src, 'H', bounded), want


def programs():
    for kind in KINDS:
        for way in AFTER:
            for b in (0, 1):
                yield f'after_{kind}_{way}_{"bounded" if b else "fixed"}', after_program(kind, way, b)
    for place in PLACES:
        for change in CHANGES:
            for way in DURING:
                for b in (0, 1):
                    p = during_program(place, change, way, b)
                    if p:
                        yield f'during_{place}_{change}_{way}_{"bounded" if b else "fixed"}', p


def run_one(ironc, work, name, src, want, memcheck):
    path = os.path.join(work, name + '.iron')
    exe = os.path.join(work, name + '.bin')
    with open(path, 'w') as f:
        f.write(src)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], cwd=work, capture_output=True, text=True, timeout=300)
    text = b.stdout + b.stderr
    if b.returncode:
        m = re.search(r'error[^\n]*', text)
        got = 'E0377' if 'error[E0377]' in text and text.count('error[') == 1 else (m.group(0) if m else text[-200:])
    else:
        tool = ['valgrind', '-q', '--error-exitcode=77', '--leak-check=full',
                '--errors-for-leak-kinds=definite'] if memcheck else []
        r = subprocess.run(tool + [exe], cwd=work, capture_output=True, text=True, timeout=300)
        lines = r.stdout.splitlines()
        drops = [x for x in lines if x.startswith('drop ')]
        if STOP in r.stderr and r.returncode and 'Invalid' not in r.stderr and 'uninit' not in r.stderr:
            got = 'stop'
        elif r.returncode:
            got = f'exit {r.returncode}: {r.stderr[:200]}'
        elif '_drops_' in name and (len(drops) != 4 + 2 * (src.count('var lo:') + src.count('val lo:'))
                                    or 'drop 9' not in drops):
            got = f'drop blocks run: {drops}'
        else:
            got = [x for x in lines if not x.startswith('drop ')]
        os.unlink(exe)
    return None if got in want else f'{name}: got {got}, want one of {want}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--sample', default='0/1', help='run the programs K, K+N, ...')
    ap.add_argument('--memcheck', action='store_true')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    a = ap.parse_args()
    k, n = map(int, a.sample.split('/'))
    if a.memcheck and not shutil.which('valgrind'):
        print('view_of_nocopy_array SKIPPED: no valgrind')
        return 0
    ironc = os.path.abspath(a.ironc)
    work = os.path.abspath(a.keep) if a.keep else tempfile.mkdtemp(prefix='view_nocopy_')
    os.makedirs(work, exist_ok=True)
    chosen = list(programs())[k::n]
    bad = []
    with cf.ThreadPoolExecutor(a.jobs) as pool:
        runs = [pool.submit(run_one, ironc, work, name, src, want, a.memcheck) for name, (src, want) in chosen]
        for r in runs:
            if r.result():
                bad.append(r.result())
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    for b in bad:
        print('FAIL', b)
    print(f'view_of_nocopy_array {"FAILED" if bad else "OK"}: {len(chosen)} programs, {len(bad)} failed')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
