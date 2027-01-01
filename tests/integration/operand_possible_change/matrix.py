#!/usr/bin/env python3
"""matrix.py IRONC [--jobs N] [--memcheck] [--keep DIR]

An operand that is kept by a retain, and a later operand (or the function
called) that changes the same place under another name (#1540).

The checker compares two names by their types and cannot say whether they are
one place, or one a part of the other. A String, a function value, a handle, and an object, a tuple, an
optional or an enum made of these is kept by a retain for the operation, so
the program is right when the two are one place as well: it is accepted, and
goes on with the value it read. A value that owns a list or a map, or holds an
interface value, is pinned instead, and the change stops the program: it is
still E0377. So is every kind where the change is of the same part of an object
of the same type behind a handle (KNOWN_PLACE).

In every cell the two names ARE one place. For each way of reaching it, one
program has all the retained kinds: it must be accepted with --borrow-check=on
and strict, and print for each kind what its twin prints, where the operand is
copied into a `val` first. Another has all the pinned kinds: each cell must be
E0377. --memcheck runs the accepted programs under valgrind."""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(n: Int) -> String { return "name number {n} long enough for the heap" }
object Label { var s: String
    var n: Int
    init(k: Int) { self.s = name(k)
        self.n = k } }
enum Tag { Named(String), Pair(String, Int), Nothing }
enum Tree { Leaf(String), Node(Tree, Tree) }
interface Shape { readonly func text() -> String }
object Square impl Shape { val s: String
    init(k: Int) { self.s = name(k) }
    readonly func text() -> String { return self.s } }
object Row { var cells: [String]
    init(k: Int) { self.cells = [name(k), name(k + 1)] } }
func square(k: Int) -> Shape { return Square(k) }
func table(k: Int) -> Map[Int, String] { val m = Map[Int, String]()
    return m }
func tree(t: Tree) -> String { match t { Tree.Leaf(s) -> { return s }
        Tree.Node(a, b) -> { return tree(a) + tree(b) } } }
'''

# name: (type, a value from `k`, its text from `x`)
RETAINED = {
    'string': ('String', 'name(k)', 'return x.upper()'),
    'optional': ('String?', 'name(k)', 'if x != null { return x }\n    return "none"'),
    'object': ('Label', 'Label(k)', 'return "{x.s} {x.n}"'),
    'tuple': ('(String, Int)', '(name(k), k)', 'val (s, n) = x\n    return "{s} {n}"'),
    'enum': ('Tag', 'Tag.Pair(name(k), k)',
             'match x { Tag.Named(s) -> { return s }\n        Tag.Pair(s, n) -> { return "{s} {n}" }\n'
             '        Tag.Nothing -> { return "" } }'),
    'recursive': ('Tree', 'Tree.Node(Tree.Leaf(name(k)), Tree.Leaf(name(k + 1)))', 'return tree(x)'),
    'function': ('func() -> String', 'speaker(k)', 'return x()'),
    'handle': ('shared Label', 'shared Label(k)', 'return "{x.s} {x.n}"'),
}
PINNED = {
    'list': ('[String]', '[name(k), name(k + 1)]', 'return x[0]'),
    'owner': ('Row', 'Row(k)', 'return x.cells[0]'),
    'interface': ('Shape', 'square(k)', 'return x.text()'),
}

# What each kind needs: the holder of the value, whose set() replaces it.
KIND = '''func make_@K(k: Int) -> @T { return @V }
func show_@K(x: @T) -> String { @S }
func use_@K(x: @T, n: Int) -> String { return show_@K(x) + " {n}" }
object H_@K { var v: @T
    var turn: func() -> Int
    init() { self.v = make_@K(1)
        self.turn = func() -> Int { return 0 } }
    func set() -> Int { self.v = make_@K(5)
        return 1 }
    func by_field() -> String { return use_@K(self.v, self.turn()) }
    func by_field_twin() -> String { val t = self.v@C
        return use_@K(t, self.turn()) } }
var g_@K: shared H_@K = shared H_@K()
func pick_@K() -> shared H_@K { return g_@K }
func kill_@K() -> Int { g_@K = shared H_@K()
    return 1 }
enum E_@K { Has(shared H_@K), None }
var e_@K: E_@K = E_@K.None
func drop_@K() -> Int { e_@K = E_@K.None
    return 1 }
object B_@K { var h: H_@K
    init() { self.h = H_@K() } }
var b_@K: B_@K = B_@K()
func renew_@K() -> Int { b_@K = B_@K()
    b_@K.h.v = make_@K(5)
    return 1 }
func whole_@K(var a: H_@K) -> String { return use_@K(a.v, renew_@K()) }
func whole_twin_@K(var a: H_@K) -> String { val t = a.v@C
    return use_@K(t, renew_@K()) }
func same_@K(h: shared H_@K) -> shared H_@K { return h }
func two_@K(var a: H_@K, var b: H_@K) -> String { return use_@K(a.v, b.set()) }
func two_twin_@K(var a: H_@K, var b: H_@K) -> String { val t = a.v@C
    return use_@K(t, b.set()) }
func own_@K(x: @T, k: shared H_@K) -> String { k.set()
    return show_@K(x) }
func own_twin_@K(x: @T, k: shared H_@K) -> String { val t = x@C
    k.set()
    return show_@K(t) }
func inner_@K(x: @T, var b: H_@K) -> String { b.set()
    return show_@K(x) }
func inner_twin_@K(x: @T, var b: H_@K) -> String { val t = x@C
    b.set()
    return show_@K(t) }
func lend_@K(var a: H_@K, var b: H_@K) -> String { return inner_@K(a.v, b) }
func lend_twin_@K(var a: H_@K, var b: H_@K) -> String { return inner_twin_@K(a.v, b) }
func arm_@K() -> String { match e_@K { E_@K.Has(h) -> { return use_@K(h.v, drop_@K()) }
        E_@K.None -> { return "" } } }
func arm_twin_@K() -> String { match e_@K { E_@K.Has(h) -> { val t = h.v@C
            return use_@K(t, drop_@K()) }
        E_@K.None -> { return "" } } }
func beside_@K(h: shared H_@K, f: func() -> Int) -> String { return use_@K(h.v, f()) }
func beside_twin_@K(h: shared H_@K, f: func() -> Int) -> String { val t = h.v@C
    return use_@K(t, f()) }
'''
# Without what is rejected in the declarations: the pinned kinds take the
# parts of KIND that the way asks for.
WAYS = {
    # way: (setup, the cell, its twin)
    'function in a field': (
        'g_@K = shared H_@K()\n    val h = g_@K\n    h.turn = func() -> Int { return g_@K.set() }',
        'h.by_field()', 'h.by_field_twin()'),
    'two var parameters': (
        'var c = [H_@K(), H_@K()]\n    val i = c.len() - 2', 'two_@K(c[i], c[0])', 'two_twin_@K(c[i], c[0])'),
    'part of what is replaced': ('b_@K = B_@K()', 'whole_@K(b_@K.h)', 'whole_twin_@K(b_@K.h)'),
    'payload of what is replaced': (
        'val o = shared H_@K()\n    e_@K = E_@K.Has(o)', 'arm_@K()', 'arm_twin_@K()'),
    'var parameters of the callee': (
        'var c = [H_@K(), H_@K()]\n    val i = c.len() - 2', 'lend_@K(c[i], c[0])', 'lend_twin_@K(c[i], c[0])'),
    'function given beside it': (
        'val h = shared H_@K()\n    val k = h', 'beside_@K(h, func() -> Int { return k.set() })',
        'beside_twin_@K(h, func() -> Int { return k.set() })'),
}
# The change is of the same part of an object of the same type: E0377.
KNOWN_PLACE = {
    'two handles': ('val h = shared H_@K()\n    val k = h', 'use_@K(h.v, k.set())', 'use_@K(t, k.set())'),
    'handle of a call': ('val h = shared H_@K()', 'use_@K(h.v, same_@K(h).set())', 'use_@K(t, same_@K(h).set())'),
    'temporary handle': ('g_@K = shared H_@K()\n    val h = g_@K', 'use_@K(pick_@K().v, kill_@K())', 'use_@K(t, kill_@K())'),
    'changed by the callee': ('val h = shared H_@K()\n    val k = h', 'own_@K(h.v, k)', 'own_twin_@K(h.v, k)'),
    'element of a loop': (
        'val h = shared H_@K()\n    val hs = [h, shared H_@K()]\n    val k = h', None, None),
}
# Only for a String: the operations that are no call.
OPERATIONS = {
    'interpolation': '"{h.v} {k.set()}"',
    'join': 'h.v + "{k.set()}"',
    'comparison': '"{h.v == again(k)}"',
    'compound': 'compound(h, k)',
    'subscript of it': '"{h.v[k.set()]}"',
    'method of it': '"{h.v.contains("{k.set()}")}"',
    'three operands': 'three(h.v, k.set(), h.v)',
}
OPS_HEAD = '''func again(var k: H_string) -> String { k.set()
    return name(1) }
func compound(var h: H_string, var k: H_string) -> String { var out = h.v
    out += "{h.v}{k.set()}"
    return out }
func three(a: String, n: Int, b: String) -> String { return a + "{n}" + b }
'''
# What each operation gives: the operand as it was before set().
OPS_WANT = {
    'interpolation': '"{name(1)} 1"',
    'join': 'name(1) + "1"',
    'comparison': '"true"',
    'compound': 'name(1) + name(1) + "1"',
    'subscript of it': '"{name(1)[1]}"',
    'method of it': '"{name(1).contains("1")}"',
    'three operands': 'name(1) + "1" + name(5)',
}


def declared(kind, spec, copy):
    t, v, s = spec
    return (KIND.replace('@K', kind).replace('@T', t).replace('@V', v).replace('@S', s).replace('@C', copy))


def cell(way, kind, copy):
    setup, run, twin = {**WAYS, **KNOWN_PLACE}[way]
    # A cell and its twin each start from a new object.
    if run is None:
        body = '''    %s
    for x in hs {
        println("%s | {use_@K(x.v, k.set())}")
        break
    }
''' % (setup, kind)
        other = '''    %s
    for x in hs {
        val t = x.v@C
        println("%s | {use_@K(t, k.set())}")
        break
    }
''' % (setup, kind)
    else:
        body = '    %s\n    println("%s | {%s}")\n' % (setup, kind, run)
        t = '\n    val t = h.v@C' if '(t,' in twin else ''
        other = '    %s%s\n    println("%s | {%s}")\n' % (setup, t, kind, twin)
    return ('func cell_@K() {\n' + body + '}\nfunc twin_@K() {\n' + other + '}\n').replace(
        '@K', kind).replace('@C', copy)


def program(way, kinds, copy):
    out = [HEAD, 'func speaker(k: Int) -> func() -> String { val s = name(k)\n'
                 '    return func() -> String { return s } }\n']
    for k, spec in kinds.items():
        out.append(declared(k, spec, copy))
        out.append(cell(way, k, copy))
    out.append('func main() {\n')
    for k in kinds:
        out.append('    cell_%s()\n    twin_%s()\n' % (k, k))
    out.append('}\n')
    return ''.join(out)


def operations():
    out = [HEAD, declared('string', RETAINED['string'], ''), OPS_HEAD]
    for i, (op, e) in enumerate(OPERATIONS.items()):
        out.append('func op_%d(var h: H_string, var k: H_string) {\n'
                   '    val got = %s\n    println("%s | {got}")\n    println("%s | {%s}")\n}\n'
                   % (i, e, op, op, OPS_WANT[op]))
    out.append('func main() {\n' + ''.join('    var c%d = [H_string(), H_string()]\n    val i%d = c%d.len() - 2\n    op_%d(c%d[i%d], c%d[0])\n'
                                             % ((i,) * 7) for i in range(len(OPERATIONS))) + '}\n')
    return ''.join(out)


def run(cmd, cwd, limit=300):
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd=cwd, timeout=limit)
    return p.returncode, p.stdout, p.stderr


def accepted(a, d, name, text):
    """The program is accepted in both modes and each cell prints what its twin does."""
    path = os.path.join(d, name + '.iron')
    open(path, 'w').write(text)
    bad = []
    for mode in ('on', 'strict'):
        rc, out, err = run([a.ironc, 'check', '--borrow-check=' + mode, path], d)
        if rc:
            bad += ['%s, %s: %s' % (name, mode, m) for m in re.findall(r'error.*', out + err)]
    exe = os.path.join(d, name)
    rc, out, err = run([a.ironc, 'build', '--borrow-check=off', path, '-o', exe], d)
    if rc:
        return bad + ['%s does not build: %s' % (name, (out + err)[:400])], 0
    rc, out, err = run((['valgrind', '-q', '--error-exitcode=97', '--leak-check=full'] if a.memcheck else []) + [exe], d)
    if rc:
        bad.append('%s ends with %d: %s' % (name, rc, err[:400]))
    lines = out.splitlines()
    for got, want in zip(lines[::2], lines[1::2]):
        if got != want:
            bad.append('%s prints `%s`, its twin `%s`' % (name, got, want))
    return bad, len(lines) // 2


def rejected(a, d, name, way, kinds):
    """Each kind is E0377 in the function its cell is in."""
    path = os.path.join(d, name + '.iron')
    bad = []
    for kind, spec in kinds.items():
        text = program(way, {kind: spec}, '')
        # The twin would copy a value that is never copied: only the cell.
        text = re.sub(r'func (own_twin|inner_twin|two_twin|lend_twin|beside_twin|whole_twin|arm_twin)_\w+\(.*?\n(?=func |object |var |$)',
                      '', text, flags=re.S)
        text = re.sub(r'\n    func by_field_twin.*?self\.turn\(\)\) \} \}', ' }', text, flags=re.S)
        text = re.sub(r'func twin_\w+\(\) \{.*?\n\}\n', '', text, flags=re.S)
        text = re.sub(r'    twin_\w+\(\)\n', '', text)
        open(path, 'w').write(text)
        rc, out, err = run([a.ironc, 'check', '--borrow-check=on', path], d)
        codes = re.findall(r'error\[(E\d+)\]', out + err)
        if not codes or set(codes) != {'E0377'}:
            bad.append('%s, %s: %s, not E0377' % (name, kind, codes or 'accepted'))
        sites = ''.join(re.findall(r'\n +\d+ \|(.*)', out + err))
        want = {'function in a field': 'self.turn()', 'two var parameters': 'b.set()', 'changed by the callee': 'own_',
                'var parameters of the callee': 'inner_',
                'function given beside it': 'f()',
                'part of what is replaced': 'renew_', 'payload of what is replaced': 'drop_'}.get(way, 'set()')
        if codes and want not in sites:
            bad.append('%s, %s: no error at `%s`' % (name, kind, want))
    return bad, len(kinds)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--memcheck', action='store_true')
    ap.add_argument('--keep')
    a = ap.parse_args()
    a.ironc = os.path.abspath(a.ironc)
    with tempfile.TemporaryDirectory() as tmp:
        d = a.keep or tmp
        os.makedirs(d, exist_ok=True)
        jobs = []
        for i, way in enumerate(WAYS):
            slug = way.replace(' ', '_')
            jobs.append((way, accepted, (a, d, 'kept_' + slug, program(way, RETAINED, ''))))
            if not a.memcheck:
                jobs.append((way, rejected, (a, d, 'pinned_' + slug, way, PINNED)))
        for way in KNOWN_PLACE if not a.memcheck else ():
            jobs.append((way, rejected, (a, d, 'known_' + way.replace(' ', '_'), way, {**RETAINED, **PINNED})))
        jobs.append(('operations', accepted, (a, d, 'operations', operations())))
        with ThreadPoolExecutor(a.jobs) as ex:
            results = list(ex.map(lambda j: j[1](*j[2]), jobs))
        cells = sum(n for _, n in results)
        bad = [b for bs, _ in results for b in bs]
    for b in bad:
        print('FAIL ' + b)
    want = len(WAYS) * len(RETAINED) + len(OPERATIONS) + (
        0 if a.memcheck else len(WAYS) * len(PINNED) + len(KNOWN_PLACE) * len({**RETAINED, **PINNED}))
    if cells != want:
        print('FAIL %d cells ran, not %d' % (cells, want))
        bad.append('')
    print('%d cells, %d wrong' % (cells, len(bad)))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
