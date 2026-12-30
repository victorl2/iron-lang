#!/usr/bin/env python3
"""An object that a function value returns out of what it captured (#3970).

`app(func() -> shared Acc { return b.a })`: `app` writes or reads what its
parameter returns, and only the caller sees that it is what `b` leads to. Each
way to write the function is crossed with what `app` does with the result,
with where the call is (a function the task calls, a method, the task itself,
or the code beside the task) and with what the other thread does to the same
object, which it has from a global. A race must be E0379 or E0380 in every
checked mode. The twin has an object of its own behind the field and must
pass, and so must the program that waits for the task first.

    returned_field_matrix.py IRONC [--jobs N] [-k TEXT] [--keep DIR] [--list] [--tsan]

With --tsan the programs are built with the checker off and run: a race must be
reported in the racy ones and none in their twins.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

PRELUDE = '''object Acc {
    var v: Int
    init(v: Int) { self.v = v }
}
object Hold {
    var a: shared Acc
    init(a: shared Acc) { self.a = a }
}
object Deep { val h: shared Hold }
object Hook { val f: func() -> shared Acc }
var cur = shared Acc(0)
func bump(a: shared Acc) { for i in range(20000) { a.v += 1 } }
func see(a: shared Acc) {
    var s = 0
    for i in range(20000) { s += a.v }
    println("{s}")
}
func peek() -> Int {
    var s = 0
    for i in range(20000) { s += cur.v }
    return s
}
'''
FIRE = 'func fire() { for i in range(20000) { cur.v += 1 } }\n'
F = 'f: func() -> shared Acc'
# What `app` does with the result: (writes, declarations, call of it).
USES = {
    'writes_named':  (True, f'func app({F}) {{\n    val a = f()\n    for i in range(20000) {{ a.v += 1 }}\n}}\n', 'app({K})'),
    'writes_direct': (True, f'func app({F}) {{ for i in range(20000) {{ f().v += 1 }} }}\n', 'app({K})'),
    'writes_callee': (True, f'func app({F}) {{ bump(f()) }}\n', 'app({K})'),
    'writes_given':  (True, f'func app(g: func(shared Acc) -> Void, {F}) {{ g(f()) }}\n', 'app(bump, {K})'),
    'writes_deep':   (True, f'func ap2({F}) {{ bump(f()) }}\nfunc app({F}) {{ ap2(f) }}\n', 'app({K})'),
    'writes_back':   (True, f'func app({F}) -> shared Acc {{ return f() }}\n', 'bump(app({K}))'),
    'reads_named':   (False, f'func app({F}) {{\n    val a = f()\n    var s = 0\n    for i in range(20000) {{ s += a.v }}\n    println("{{s}}")\n}}\n', 'app({K})'),
    'reads_direct':  (False, f'func app({F}) {{\n    var s = 0\n    for i in range(20000) {{ s += f().v }}\n    println("{{s}}")\n}}\n', 'app({K})'),
    'reads_callee':  (False, f'func app({F}) {{ see(f()) }}\n', 'app({K})'),
    'reads_given':   (False, f'func app(g: func(shared Acc) -> Void, {F}) {{ g(f()) }}\n', 'app(see, {K})'),
    'reads_deep':    (False, f'func ap2({F}) {{ see(f()) }}\nfunc app({F}) {{ ap2(f) }}\n', 'app({K})'),
    'reads_back':    (False, f'func app({F}) -> shared Acc {{ return f() }}\n', 'see(app({K}))'),
}
R = 'func() -> shared Acc { return %s }'
# How the function is written where `b` is a `shared Hold`: (statements before,
# the function, declarations).
WAYS = {
    'field':     ('', R % 'b.a', ''),
    'copied':    ('val q = b.a\n', R % 'q', ''),
    'in_body':   ('', 'func() -> shared Acc {\n    val q = b.a\n    return q\n}', ''),
    'named':     ('val k = ' + R % 'b.a' + '\n', 'k', ''),
    'deep':      ('val d = Deep(b)\n', R % 'd.h.a', ''),
    'item':      ('val l = [b.a]\n', R % 'l[0]', ''),
    'getter':    ('', R % 'out(b)', 'func out(b: shared Hold) -> shared Acc { return b.a }\n'),
    'made':      ('', 'mk(b)', 'func mk(b: shared Hold) -> func() -> shared Acc { return ' + R % 'b.a' + ' }\n'),
    'chosen':    ('', 'func() -> shared Acc {\n    if b.a.v < 0 { return shared Acc(1) }\n    return b.a\n}', ''),
    'wrapped':   ('val k = ' + R % 'b.a' + '\n', R % 'k()', ''),
}
# Where the call is. {C}: the call with what is before it.
PLACES = {
    'callee': ('func go(b: shared Hold) {\n{C}\n}\n', 'go(b)'),
    'method': ('object Run {\n    val b: shared Hold\n    func go() {\n        val b = self.b\n{C}\n    }\n}\n', 'var r = Run(b)\nr.go()'),
    'task':   ('', '{C}'),
}
# What the other thread does, by the global `cur` or by the local `z`.
OTHERS = {'fire': (True, 'fire()'), 'stmt': (True, 'cur.v += 1'), 'peek': (False, 'println("{peek()}")'),
          'bump': (True, 'bump(z)'), 'see': (False, 'see(z)')}

def refused(kind, way, place, other, beside):
    """Correct programs that are refused, by rules that were there before: a
    closure that a callee made is any of its type, for a task or a global, and a write of the global's
    object in the statement itself is compared by the type of the object."""
    return kind != 'race' and way == 'made' and (not beside or kind == 'own' and other == 'peek') or kind == 'own' and other == 'stmt' and place != 'callee'


# Other ways to come to it: (declarations, the statement beside a task that
# uses `z`). `cur` and `b` are the object of `z` in the race, and others in the
# twin.
GET = 'func get() -> shared Acc { return cur }\nfunc ap(f: func() -> shared Acc) { bump(f()) }\nfunc rd(f: func() -> shared Acc) { see(f()) }\n'
CPS = GET + 'func cps(f: func() -> shared Acc, c: func(func() -> shared Acc) -> Void) { c(f) }\n'
IFACE = GET + ('interface Runs { func go(g: func(shared Acc) -> Void) }\nobject One impl Runs {\n    var n: Int\n    init() { self.n = 0 }\n'
               '    func go(g: func(shared Acc) -> Void) {\n        self.n += 1\n        g(get())\n    }\n}\n')
CHAN = GET + ('val SENT = Channel[shared Acc](2)\nfunc took() -> shared Acc {\n    val x = SENT.recv()\n    if x != null { return x }\n'
              '    return shared Acc(1)\n}\n')
NAMED = GET + ('object Made {\n    val n: Int\n    init of(g: func(shared Acc) -> Void) {\n        self.n = 1\n        g(get())\n    }\n}\n')
LAMBDA = 'func(k: func() -> shared Acc) { %s(k) }'
MORE = {
    'iface':          (IFACE, 'var r: Runs = One()\nr.go(bump)'),
    'iface_reads':    (IFACE, 'var r: Runs = One()\nr.go(see)'),
    'iface_param':    (IFACE + 'func hand(var r: Runs, g: func(shared Acc) -> Void) { r.go(g) }\n', 'var r: Runs = One()\nhand(r, bump)'),
    'named_init':     (NAMED, 'val m = Made.of(bump)\nprintln("{m.n}")'),
    'channel':        (CHAN, 'SENT.send(cur)\nap(func() -> shared Acc { return took() })'),
    'channel_reads':  (CHAN, 'SENT.send(cur)\nrd(func() -> shared Acc { return took() })'),
    'lambda_param':   (CPS, 'cps(get, ' + LAMBDA % 'ap' + ')'),
    'lambda_param_reads': (CPS, 'cps(get, ' + LAMBDA % 'rd' + ')'),
    'lambda_local':   (CPS, 'val l = ' + LAMBDA % 'rd' + '\nl(get)'),
    'lambda_each':    (CPS, 'val l = [get]\nl.forEach(' + LAMBDA % 'rd' + ')'),
    'lambda_captured': (CPS, 'cps(func() -> shared Acc { return b }, ' + LAMBDA % 'rd' + ')'),
    'renamed':        (GET + 'func ren(f: func() -> shared Acc) {\n    val k = f\n    ap(k)\n}\nfunc go(b: shared Hold) { ren(func() -> shared Acc { return b.a }) }\n',
                       'val h = shared Hold(b)\ngo(h)'),
}


def more():
    for name, (decls, code) in MORE.items():
        for kind in ('race', 'own'):
            body = ('val z = shared Acc(0)\nval b = ' + ('z' if kind == 'race' else 'shared Acc(1)') + '\ncur = b\n'
                    'val t = spawn("t") {\n    bump(z)\n    return 0\n}\n' + code + '\nawait t')
            yield kind, 'more.' + name, PRELUDE + decls + 'func main() {\n' + pad(body) + '\n}\n'


def pad(text, n=4):
    return '\n'.join(' ' * n + l for l in text.strip('\n').split('\n'))


def program(way, use, place, other, kind, beside):
    before, fn, d1 = WAYS[way]
    writes, d2, call = USES[use]
    code = before + call.replace('{K}', fn)
    decl, at = PLACES[place]
    decl = decl.replace('{C}', pad(code, 8 if place == 'method' else 4))
    at = at.replace('{C}', code)
    if 'z' in other:
        made = 'val b = shared Hold(shared Acc(0))\nval z = ' + ('shared Acc(0)' if kind == 'own' else 'b.a') + '\n'
    else:
        made = 'val b = shared Hold(' + ('shared Acc(0)' if kind == 'own' else 'cur') + ')\n'
    end = 'await t\n'
    first, second = (at, other) if not beside else (other, at)
    task = 'val t = spawn("t") {\n' + pad(first) + '\n    return 0\n}\n'
    body = made + task + (end + second + '\n' if kind == 'joined' else second + '\n' + end)
    return PRELUDE + (FIRE if other == 'fire()' else '') + d1 + d2 + decl + 'func main() {\n' + pad(body) + '\n}\n'


def cells_of():
    for way in WAYS:
        for use, (writes, _, _) in USES.items():
            for place in PLACES:
                for name, (w2, other) in OTHERS.items():
                    if not writes and not w2:
                        continue
                    for beside in (False, True):
                        # (A task may not write a global, whatever is beside it.)
                        if beside and name in ('fire', 'stmt'):
                            continue
                        cell = f'{way}.{use}.{place}.{name}' + ('.beside' if beside else '')
                        yield 'race', cell, program(way, use, place, other, 'race', beside)
                        yield 'own', cell, program(way, use, place, other, 'own', beside)
                        if beside and name in ('peek', 'see') or not writes and name == 'fire':
                            yield 'joined', cell, program(way, use, place, other, 'joined', beside)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--keep')
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--tsan', action='store_true')
    ap.add_argument('--modes', default='default,on,strict')
    ap.add_argument('--part', default='0/1', help='I/N: every Nth program, from the Ith')
    ap.add_argument('-k', default='')
    ap.add_argument('--names', help='a file with the names of the programs to take')
    a = ap.parse_args()
    ironc = os.path.abspath(a.ironc)
    cells = [c for c in [*more(), *cells_of()] if a.k in f'{c[0]}.{c[1]}']
    if a.names:
        names = set(open(a.names).read().split())
        cells = [c for c in cells if f'{c[0]}.{c[1]}' in names]
    part, parts = map(int, a.part.split('/'))
    cells = cells[part::parts]
    tmp = a.keep or tempfile.mkdtemp(prefix='returned_field_')
    os.makedirs(tmp, exist_ok=True)

    def one(c):
        kind, cell, text = c
        name = f'{kind}.{cell}'
        where = os.path.join(tmp, name)
        os.makedirs(where, exist_ok=True)
        path = os.path.join(where, 'p.iron')
        with open(path, 'w') as f:
            f.write(text)
        out = []
        if a.tsan:
            env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0')
            exe = os.path.join(where, 'p')
            r = subprocess.run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', exe], cwd=where, env=env,
                               capture_output=True, text=True, timeout=300)
            if r.returncode:
                return [(False, name, 'build', r.stderr[-300:])]
            seen = False
            for _ in range(5 if kind == 'race' else 2):
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                seen = seen or 'data race' in r.stderr
            shutil.rmtree(where)
            return [(seen == (kind == 'race'), name, 'tsan', 'race' if seen else 'none')]
        for mode in a.modes.split(','):
            cmd = [ironc, 'check', path] + ([] if mode == 'default' else [f'--borrow-check={mode}'])
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            codes = sorted({l[6:11] for l in (r.stdout + r.stderr).split('\n') if l.startswith('error[')})
            way, _, place, other, *beside = cell.split('.') + ([''] * 2 if cell.startswith('more.') else [])
            if kind == 'race' or refused(kind, way, place, other, beside):
                ok = r.returncode != 0 and bool(codes) and set(codes) <= {'E0379', 'E0380'}
            else:
                ok = r.returncode == 0
            out.append((ok, name, mode, ','.join(codes) or ('accepted' if r.returncode == 0 else f'rc {r.returncode}')))
        return out

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        res = [x for r in ex.map(one, cells) for x in r]
    wrong = 0
    for ok, name, mode, got in res:
        if a.list or not ok:
            print('ok  ' if ok else 'FAIL', name, f'[{mode}]', got)
        wrong += not ok
    print(f'returned_field_matrix{"" if wrong else " OK"}: {len(res) - wrong} of {len(res)} answers as expected, '
          f'{len(cells)} programs')
    if not a.keep:
        shutil.rmtree(tmp)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
