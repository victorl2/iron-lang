#!/usr/bin/env python3
"""exact.py IRONC [--jobs N]

Two places the operand rule knows to be two, or to be changed by nothing
(#1540): elements of a local list with literal indices that differ, objects two
`val` handles were made with, a `val` or a parameter passed by value that a
closure shares, and a place that is only given to a function value. Each
correct program is accepted with --borrow-check=on and strict and runs clean;
each twin in which the places are one, or may be, is E0377."""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

PRELUDE = '''func name(n: Int) -> String { return "a name long enough for the heap, number {n}" }
func size(xs: [String], n: Int) -> Int { return xs.len() + n + xs[0].len() }
object C { var s: String
    var items: [String]
    init(n: Int) { self.s = name(n)
        self.items = [name(n)] }
    func grow() -> Int { self.items = [name(8), name(9)]
        return 1 }
    func absorb(o: C) { self.items.push(o.s)
        self.items = [name(3)]
        for x in o.items { self.items.push(x) } }
    func absorb_n(o: C, n: Int) { self.items = [name(n)]
        self.items.push(o.items[0]) } }
func mix(var a: C, b: C) { a.items = [b.items[0], name(4)]
    a.items.push(b.items[0]) }
func mix_all(var a: C, b: C, all: [C]) { a.items = [b.items[0], name(4)]
    a.items.push(all[0].items[0]) }
func rev(var xs: [C]) -> Int { xs.reverse()
    return 7 }
func late(b: C, n: Int, var a: C) { a.items = [name(n)]
    a.items.push(b.items[0]) }
object W { var parts: [C]
    var pair: [[C]]
    init() { self.parts = [C(1), C(2)]
        self.pair = [[C(1), C(2)], [C(3), C(4)]] } }
var gl: [C] = [C(1), C(2)]
'''
# Correct: accepted, and clean under valgrind.
ACCEPTED = {}
# The twin that is one place, or that the code does not show to be two: E0377.
REJECTED = {}


def M(b, h=''):
    return PRELUDE + h + '//iron:borrow\nfunc main() {\n    ' + b.replace('\n', '\n    ') + '\n}\n'


ACCEPTED['idx_method'] = M(
    'var c = [C(1), C(2)]\nc[1].absorb(c[0])\nprintln("{c[1].items.len()}")')
ACCEPTED['idx_function'] = M(
    'var c = [C(1), C(2)]\nmix(c[0], c[1])\nprintln("{c[0].items[0]}")')
ACCEPTED['idx_fixed'] = M(
    'var c: [C; 2] = [C(1), C(2)]\nmix(c[0], c[1])\nprintln("{c[0].items[0]}")')
ACCEPTED['idx_nested'] = M(
    'var w = W()\nmix(w.pair[0][1], w.pair[1][1])\nprintln("{w.pair[0][1].items[0]}")')
ACCEPTED['idx_nested_inner'] = M(
    'var w = W()\nmix(w.pair[0][1], w.pair[0][0])\nprintln("{w.pair[0][1].items[0]}")')
ACCEPTED['idx_part'] = M(
    'var w = W()\nw.parts[0].absorb(w.parts[1])\nprintln("{w.parts[0].items[0]}")')
ACCEPTED['idx_literal_beside'] = M(
    'var c = [C(1), C(2)]\nc[1].absorb_n(c[0], 5)\nprintln("{c[1].items[1]}")')
ACCEPTED['fresh_list'] = M(
    'val a = shared C(1)\nval b = shared C(2)\nprintln("{size(a.items, b.grow())}")')
ACCEPTED['fresh_loop'] = M(
    'for i in range(3) {\n    val a = shared C(i)\n    val b = shared C(2)\n    println("{size(a.items, b.grow())}")\n}')
ACCEPTED['fresh_escaped'] = M(
    'val a = shared C(1)\nval b = shared C(2)\nval all = [a, b]\nprintln("{size(a.items, b.grow())} {all.len()}")')
ACCEPTED['fixed_captured_val'] = M(
    'val xs = [name(1), name(2)]\nprintln("{size(xs, ap(func() -> Int { return xs.len() }))}")','func ap(f: func() -> Int) -> Int { return f() }\n')
ACCEPTED['fixed_param_list'] = M(
    'println("{via([name(1)], func() -> Int { return 2 })}")','func via(xs: [String], f: func() -> Int) -> Int { return ap(func() -> Int { return size(xs, f()) }) }\nfunc ap(f: func() -> Int) -> Int { return f() }\n')
ACCEPTED['given_list'] = M(
    'var xs = [name(1)]\nval fs = [func(ys: [String]) -> Int { return ys.len() }]\nprintln("{size(xs, fs[0](xs))}")')
ACCEPTED['given_list_forwarded'] = M(
    'var xs = [name(1)]\nprintln("{size(xs, fwd(xs, func(ys: [String]) -> Int { return ys.len() }))}")','func fwd(xs: [String], f: func([String]) -> Int) -> Int { return f(xs) }\n')

ACCEPTED['compound_parameter'] = M(
    'var c = C(1)\nvar out = name(2)\nadd(out, c)\nprintln(out)',
    'func add(var out: String, var c: C) { out += c.items.pop() }\n')
ACCEPTED['set_after_change'] = M(
    'var xs = [name(1), name(2)]\nxs.set(0, fresh(xs))\nxs.set_unchecked(0, fresh(xs))\nprintln("{xs[0]} {xs.len()}")',
    'func fresh(var xs: [String]) -> String { xs = [name(7)]\n    return name(3) }\n')

REJECTED['idx_self'] = M(
    'var w = W2()\nw.go()','object W2 { var parts: [C]\n    init() { self.parts = [C(1), C(2)] }\n    func go() { self.parts[1].absorb(self.parts[0]) } }\n')
REJECTED['idx_same'] = M(
    'var c = [C(1), C(2)]\nc[1].absorb(c[1])')
REJECTED['idx_same_fn'] = M(
    'var c = [C(1), C(2)]\nmix(c[1], c[1])')
REJECTED['idx_variable'] = M(
    'var c = [C(1), C(2)]\nval i = c.len() - 1\nc[i].absorb(c[1])')
REJECTED['idx_order'] = M(
    'var c = [C(1), C(2)]\nlate(c[0], rev(c), c[1])')
REJECTED['idx_third'] = M(
    'var c = [C(1), C(2)]\nmix_all(c[1], c[0], c)')
REJECTED['idx_global'] = M(
    'gl[1].absorb(gl[0])')
REJECTED['idx_captured'] = M(
    'var c = [C(1), C(2)]\nrun3(c[1], c[0], func() { c.reverse() })','func run3(var a: C, b: C, f: func() -> Void) { f()\n    a.grow()\n    println(b.items[0]) }\n')
REJECTED['idx_same_outer'] = M(
    'var w = W()\nmix(w.pair[0][1], w.pair[0][1])')
REJECTED['two_names_list'] = M(
    'val a = shared C(1)\nval b = a\nprintln("{size(a.items, b.grow())}")')
REJECTED['fresh_vs_param'] = M(
    'val a = shared C(1)\nprintln("{t(a, a)}")','//iron:borrow\nfunc t(a: shared C, b: shared C) -> Int { return size(a.items, b.grow()) }\n')
REJECTED['fresh_vs_var'] = M(
    'val a = shared C(1)\nvar b = shared C(2)\nb = a\nprintln("{size(a.items, b.grow())}")')
REJECTED['fresh_vs_inner'] = M(
    'val a = shared C(1)\nval k = shared K(a)\nprintln("{size(a.items, k.c.grow())}")','object K { var c: shared C\n    init(c: shared C) { self.c = c } }\n')
# The view that is returned outlives what the call keeps.
REJECTED['view_of_a_part'] = M(
    'var c = [C(1), C(2)]\nval i = c.len() - 2\nrun(c[i], c[0])',
    'func run(var a: C, var b: C) { val v = bytes_of(a.s, ren(b))\n    println("{v.len()}") }\n'
    'func ren(var b: C) -> Int { b.s = name(6)\n    return 1 }\n'
    'func bytes_of(s: String, n: Int) -> View[UInt8] { return s.bytes() }\n')
REJECTED['view_of_a_part_by_callee'] = M(
    'var c = [C(1), C(2)]\nval i = c.len() - 2\nrun(c[i], c[0])',
    'func run(var a: C, var b: C) { val v = bytes_of(a.s, b)\n    println("{v.len()}") }\n'
    'func bytes_of(s: String, var b: C) -> View[UInt8] { b.s = name(6)\n    return s.bytes() }\n')
# The index counts in the list that was named (index_operand/matrix.py).
REJECTED['set_index_changes'] = M(
    'var xs = [name(1), name(2)]\nxs.set(first(xs), name(4))\nprintln(xs[1])',
    'func first(var xs: [String]) -> Int { xs = [name(8), name(9)]\n    return 1 }\n')
REJECTED['set_in_replaced_element'] = M(
    'var g = [[name(1)], [name(2)]]\ng[0].set(0, drop_all(g))',
    'func drop_all(var g: [[String]]) -> String { g = [[name(5)]]\n    return name(6) }\n')
# The value is kept, the place it is stored in is not.
REJECTED['compound_element'] = M(
    'add(gs.items)', 'var gs = C(1)\nfunc wipe() -> String { gs = C(5)\n    gs.items = []\n    return "W" }\n'
    'func add(var xs: [String]) { xs[0] += wipe() }\n')
REJECTED['given_capture'] = M(
    'var xs = [name(1)]\nval r = size(xs, ap2(xs, func(ys: [String]) -> Int { xs = [name(5)]\n    return ys.len() }))\nprintln("{r}")','func ap2(xs: [String], f: func([String]) -> Int) -> Int { return f(xs) }\n')
REJECTED['given_global'] = M(
    'println("{size(gx, chg(gx))}")','var gx = [name(1)]\nvar chg = func(ys: [String]) -> Int { gx = [name(5)]\n    return ys.len() }\n')
REJECTED['captured_var'] = M(
    'var xs = [name(1)]\nval r = size(xs, ap(func() -> Int { xs = [name(4)]\n    return 1 }))\nprintln("{r}")','func ap(f: func() -> Int) -> Int { return f() }\n')
REJECTED['val_global_param'] = M(
    'println("{own(gl2)}")','var gl2 = [name(1)]\nfunc own(xs: [String]) -> String { gl2 = [name(2)]\n    return xs[0] }\n')


def check(ironc, mode, path):
    p = subprocess.run([ironc, 'check', '--borrow-check=' + mode, path], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, cwd=os.path.dirname(path), timeout=120)
    return p.returncode, set(re.findall(r'error\[(E\d+)\]', p.stdout))


def one(job):
    ironc, d, name, text, good = job
    path = os.path.join(d, name + '.iron')
    open(path, 'w').write(text)
    bad = []
    for mode in ('on', 'strict'):
        rc, codes = check(ironc, mode, path)
        if good and rc:
            bad.append('%s: rejected with %s: %s' % (name, mode, sorted(codes)))
        if not good and codes != {'E0377'}:
            bad.append('%s: %s with %s, not E0377' % (name, sorted(codes) or 'accepted', mode))
    if good and not bad:
        exe = os.path.join(d, name)
        b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, cwd=d, timeout=300)
        if b.returncode:
            return ['%s: does not build: %s' % (name, b.stdout[:300])]
        memcheck = ['valgrind', '-q', '--error-exitcode=97'] if shutil.which('valgrind') else []
        r = subprocess.run(memcheck + [exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=300)
        if r.returncode or not r.stdout:
            bad.append('%s: ends with %d: %s' % (name, r.returncode, r.stderr[:300]))
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory() as d:
        jobs = [(ironc, d, 'good_' + k, v, True) for k, v in ACCEPTED.items()]
        jobs += [(ironc, d, 'wrong_' + k, v, False) for k, v in REJECTED.items()]
        with ThreadPoolExecutor(a.jobs) as ex:
            bad = [b for bs in ex.map(one, jobs) for b in bs]
    for b in bad:
        print('FAIL ' + b)
    print('%d correct programs, %d wrong ones, %d failures' % (len(ACCEPTED), len(REJECTED), len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
