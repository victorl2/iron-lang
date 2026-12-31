#!/usr/bin/env python3
"""A callee that runs its function parameter lends a place to a call of its
own (#1534), whatever way the parameter came to that call (#2148).

usage: matrix.py <ironc> <work dir>

Each way (`WAYS`) by each lending call (`LENDS`). In a cell of WAYS the
callee may run the parameter while the list is lent, and the caller gives a
function that replaces the list: E0377 at the caller in the three modes, as
for the parameter by its name, and without the checker the program stops at
the pin of the list. A caller that gives a function which leaves the list
alone is accepted. In a cell of QUIET another function runs while the list
is lent and the parameter runs before or after: the caller that replaces the
list is accepted and prints what it should. In a cell of KEPT the function
comes out of storage that anything could have written: a known gap, accepted
and stopped at run time (borrow_operand_gaps).
"""
import os
import re
import subprocess
import sys

IRONC, WORK = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])

PRELUDE = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func nop() {}
func after(xs: [String], f: func() -> Void) -> Int {
    f()
    return xs[0].upper().len() + xs.len()
}
object Holder { val cb: func() -> Void }
object Pair {
    val a: func() -> Void
    val b: func() -> Void
}
object Job {
    var cb: func() -> Void
    init(cb: func() -> Void) { self.cb = cb }
}
object Armed {
    var cb: func() -> Void
    init(cb: func() -> Void) {
        self.cb = cb
        self.arm()
    }
    func arm() { self.cb = nop }
}
object Copied {
    var cb: func() -> Void
    init(cb: func() -> Void) { self.cb = cb }
    copy { self.cb = nop }
}
object Handed {
    var cb: func() -> Void
    init(cb: func() -> Void) {
        self.cb = cb
        disarm(self)
    }
}
func disarm(var h: Handed) { h.cb = nop }
func put(var g: func() -> Void, f: func() -> Void) { g = f }
func held(f: func() -> Void) -> Holder { return Holder(f) }
object Many { val fs: [func() -> Void] }
object Nest { val inner: Holder }
func same(f: func() -> Void) -> func() -> Void { return f }
func twice(f: func() -> Void) -> func() -> Void {
    return func() {
        f()
        f()
    }
}
func quiet_of(f: func() -> Void) -> func() -> Void {
    f()
    return nop
}
object Bag {
    var items: [String]
    init() { self.items = [name(1), name(2)] }
@METHODS@
}
'''

# name: (statements before the call, the function value given to it)
WAYS = {
    'param': ('', 'f'),
    'val': ('val g = f', 'g'),
    'var': ('var g = f', 'g'),
    'var_assigned': ('var g = nop\ng = f', 'g'),
    'var_in_branch': ('var g = nop\nif n > 0 { g = f }', 'g'),
    'var_in_loop': ('var g = nop\nfor i in range(n) { g = f }', 'g'),
    'var_from_match': ('val g = match n {\n    0 -> nop\n    else -> f\n}', 'g'),
    'var_of_var': ('var g = f\nvar k = g', 'k'),
    'val_of_var': ('var g = f\nval k = g', 'k'),
    'var_given_back': ('var g = f\ng()\ng = nop\ng = f', 'g'),
    'var_set_in_lambda': ('var g = f\nval s = func() { g = f }\ns()', 'g'),
    'lambda_runs_var': ('var g = f', 'func() { g() }'),
    'val_lambda_runs_var': ('var g = f\nval k = func() { g() }', 'k'),
    'lambda_runs_lambda_var': ('var k = func() { f() }', 'func() { k() }'),
    'lambda_runs_lambda_field': ('val k = Holder(func() { f() })', 'func() { k.cb() }'),
    'lambda_runs_lambda_result': ('val k = same(func() { f() })', 'func() { k() }'),
    'lambda_in_var': ('var g = nop\ng = func() { f() }', 'g'),
    'list': ('val fs = [f]', 'fs[0]'),
    'list_second': ('val fs = [nop, f]', 'fs[1]'),
    'list_index': ('val fs = [nop, f]', 'fs[n]'),
    'list_after_mixed': ('val h = f\nvar g = nop\nval s = func() { g = h }\nval fs = [g, h]', 'fs[n]'),
    'list_of_var': ('var g = f\nval fs = [g]', 'fs[0]'),
    'list_index_val': ('val fs = [nop, f]\nval i = 1', 'fs[i]'),
    'list_of_lists': ('val fs = [[nop], [nop, f]]', 'fs[1][n]'),
    'list_field': ('val ks = [Holder(nop), Holder(f)]', 'ks[n].cb'),
    'field_list': ('val k = Many([nop, f])', 'k.fs[1]'),
    'field': ('val k = Holder(f)', 'k.cb'),
    'field_second': ('val k = Pair(nop, f)', 'k.b'),
    'field_of_init': ('val k = Job(f)', 'k.cb'),
    'field_nested': ('val k = Nest(Holder(f))', 'k.inner.cb'),
    'field_of_val': ('val h = Holder(f)\nval k = Nest(h)', 'k.inner.cb'),
    'field_in_lambda': ('val k = Holder(f)', 'func() { k.cb() }'),
    'field_to_var': ('val k = Holder(f)\nvar g = k.cb', 'g'),
    'tuple': ('val (g, m) = (f, 1)', 'g'),
    'result': ('', 'same(f)'),
    'result_in_val': ('val g = same(f)', 'g'),
    'result_of_result': ('val g = same(same(f))', 'g'),
    'result_runs_it': ('val g = twice(f)', 'g'),
    'result_of_var': ('var g = f\nval k = same(g)', 'k'),
    'result_of_lambda': ('var g = same(func() { f() })', 'g'),
}
QUIET = {
    'copy_block': ('val k = Copied(f)\nval m = k\nf()', 'm.cb'),
    'copy_block_in_list': ('val k = Copied(f)\nval ks = [k]\nf()', 'ks[0].cb'),
    'var_put': ('var g = f\ng()\nput(g, nop)', 'g'),
    'var_lambda_put': ('var g = f\ng()\nval s = func() { g = nop }\ns()', 'g'),
    'var_set_later': ('var g = nop\nval s = func() { g = f }\nf()', 'g'),
    'index_val': ('val fs = [f, nop]\nval i = 1\nfs[0]()', 'fs[i]'),
    'init_replaces': ('val k = Armed(f)\nf()', 'k.cb'),
    'init_hands_on': ('val k = Handed(f)\nf()', 'k.cb'),
    'var_was': ('var g = f\ng()\ng = nop', 'g'),
    'var_lambda_was': ('var g = f\ng()\ng = nop', 'func() { g() }'),
    'other_var': ('var g = f\nvar k = nop\ng()', 'k'),
    'other_element': ('val fs = [nop, f]\nfs[1]()', 'fs[0]'),
    'other_field': ('val k = Pair(nop, f)\nk.b()', 'k.a'),
    'other_result': ('val g = quiet_of(f)', 'g'),
    'other_in_tuple': ('val (g, k) = (f, nop)\ng()', 'k'),
}
KEPT = {
    'copy_made': ('val k = Holder(f)\nval m = k.copy()', 'm.cb'),
    'set_in_lambda': ('var g = nop\nval s = func() { g = f }\ns()', 'g'),
    'set_by_callee': ('var g = nop\nput(g, f)', 'g'),
    'in_result_object': ('val k = held(f)', 'k.cb'),
    'pushed': ('var fs = [nop]\nfs.push(f)', 'fs[1]'),
    'field_of_handle': ('val k = shared Job(f)', 'k.cb'),
    'field_of_var': ('var k = Job(nop)\nk.cb = f', 'k.cb'),
}
# name: (is it a method, the statement that lends; @: the function value)
LENDS = {
    'handle': (False, 'return after(b.items, @)'),
    'self': (True, 'return after(self.items, @)'),
    'through': (False, 'return hand_on(b, @)'),
    'method': (False, 'return b.run(@)'),
}
HAND_ON = '''func hand_on(b: shared Bag, f: func() -> Void) -> Int {
    var g = f
    return after(b.items, g)
}
'''


def indent(text, by):
    return ''.join(' ' * by + line + '\n' for line in text.split('\n') if line)


def program(cells):
    """One caller for each cell, each on a line of its own."""
    methods, funcs, calls = [], [HAND_ON], []
    methods.append('    func run(f: func() -> Void) -> Int {\n        var g = f\n        return after(self.items, g)\n    }\n')
    for i, (ways, way, lend, change) in enumerate(cells):
        setup, value = ways[way]
        method, call = LENDS[lend]
        body = setup + '\n' + call.replace('@', value)
        if method:
            methods.append(f'    func m{i}(n: Int, f: func() -> Void) -> Int {{\n{indent(body, 8)}    }}\n')
            use = f'h.m{i}(1, '
        else:
            funcs.append(f'func t{i}(b: shared Bag, n: Int, f: func() -> Void) -> Int {{\n{indent(body, 4)}}}\n')
            use = f't{i}(h, 1, '
        given = 'h.items = [name(7)]' if change else 'hits += h.items.len()'
        calls.append(f'''func c{i}() {{
    val h = shared Bag()
    var hits = 0
    hits += 0
    val got = {use}func() {{ {given} }})
    println("{{got}} {{h.items.len()}} {{hits > 0}}")
}}
''')
    pick = ''.join(f'    if args[0] == "{i}" {{ c{i}() }}\n' for i in range(len(cells)))
    return (PRELUDE.replace('@METHODS@', ''.join(methods)) + ''.join(funcs) + ''.join(calls) +
            'func main(args: [String]) {\n' + pick + '}\n')


def write(name, text):
    path = os.path.join(WORK, name + '.iron')
    with open(path, 'w') as f:
        f.write(text)
    return path


def rejected(path, mode, text):
    """The callers that an E0377 is reported in, and other errors."""
    run = subprocess.run([IRONC, 'check', '--no-cache', '--borrow-check=' + mode, path],
                         capture_output=True, text=True, timeout=600)
    out = run.stdout + run.stderr
    lines = text.split('\n')
    hit, other = set(), []
    for code, at in re.findall(r'^error\[(E\d+)\].*\n\s*--> [^\n]*?:(\d+):\d+', out, re.M):
        k = int(at) - 1
        while k >= 0 and not lines[k].startswith('func '):
            k -= 1
        m = re.match(r'func c(\d+)\(', lines[k])
        if code == 'E0377' and m:
            hit.add(int(m.group(1)))
        else:
            other.append(f'{code} at line {at}: {lines[int(at) - 1]}')
    if run.returncode not in (0, 1) or (run.returncode and not hit and not other):
        other.append(out[-600:])
    return hit, other


def build(path):
    out = path[:-5]
    run = subprocess.run([IRONC, 'build', '--borrow-check=off', '-o', out, path], cwd=WORK,
                         capture_output=True, text=True, timeout=600)
    if run.returncode:
        errors = [line for line in (run.stdout + run.stderr).split('\n') if line.startswith('error')]
        sys.exit('does not build:\n' + '\n'.join(errors))
    return out


def main():
    os.makedirs(WORK, exist_ok=True)
    bad = []

    def label(cell):
        return f'{cell[1]} by {cell[2]}'

    def held(name, cells, want, stops):
        text = program(cells)
        path = write(name, text)
        for mode in ('on', 'strict', 'off'):
            hit, other = rejected(path, mode, text)
            bad.extend(f'{name} {mode}: {o}' for o in other)
            expected = set(range(len(cells))) if want and mode != 'off' else set()
            bad.extend(f'{name} {mode}: {label(cells[i])}: '
                       + ('accepted' if i in expected else 'rejected')
                       for i in sorted(hit ^ expected))
        exe = build(path)
        for i, cell in enumerate(cells):
            run = subprocess.run([exe, str(i)], capture_output=True, text=True, timeout=60)
            pinned = 'list changed while a pointer to one of its elements is in use' in run.stderr
            if stops:
                if not pinned or run.returncode == 0:
                    bad.append(f'{name}: {label(cell)}: does not stop at the pin: {run.stdout}{run.stderr}')
            elif run.returncode or not re.fullmatch(r'\d+ \d+ (true|false)\n', run.stdout):
                bad.append(f'{name}: {label(cell)}: {run.returncode} {run.stdout}{run.stderr}')
            elif cell[3] and run.stdout.split()[1] != '1':
                bad.append(f'{name}: {label(cell)}: the function did not run')

    held('changes', [(WAYS, w, l, True) for w in WAYS for l in LENDS], True, True)
    held('leaves', [(WAYS, w, l, False) for w in WAYS for l in LENDS], False, False)
    held('quiet', [(QUIET, w, l, True) for w in QUIET for l in LENDS], False, False)
    held('kept', [(KEPT, w, l, True) for w in KEPT for l in LENDS], False, True)
    for line in bad:
        print(line)
    cells = (2 * len(WAYS) + len(QUIET) + len(KEPT)) * len(LENDS)
    print(f'lent_param_origin_matrix {"FAILED" if bad else "OK"} ({cells} cells)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
