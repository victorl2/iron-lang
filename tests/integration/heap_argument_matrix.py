#!/usr/bin/env python3
"""An object behind a `heap` or arena binding given by value to a call whose
later operand changes it (#2973), against the same object in a local.

Such a binding has the type of its value and is lowered to its handle. The
call was given the handle and read the object when it was made, after the
later operands had run, where a local is read as it was when the argument was
evaluated. A function value, a method of an interface and a `T?` parameter
were given the handle for the object, and the C did not compile (#2984).

  kind     what the object holds: numbers, many numbers, an array, a String, a
           list, a `shared` handle, an object with a `drop` block, a `drop`
           block of its own, a part declared `nocopy`, a `Box`, a
           `StringBuilder`, a lock
  binding  heap, arena, and heap captured by the lambda that makes the call
  way      how the object is given: see WAYS

One program per kind and binding makes every way twice, once with the binding
and once with a local, and prints both. It must pass `check` in the default
mode, build, print the same for both, print for the local what this script
computes, and run under valgrind with no memory error.

Usage: heap_argument_matrix.py IRONC [--jobs N] [--only SUBSTRING]
       [--keep DIR] [--no-valgrind] [--expect-broken]
--only selects by kind-binding or by way. --expect-broken: for a compiler
without the fix; one program per way with an object of one number in a `heap`
binding (--only names another), and fails if none of them fails.
"""
import argparse
import concurrent.futures
import itertools
import os
import shutil
import subprocess
import sys
import tempfile

# kind: declarations and fields, body of init, the read, the change.
# {x} is the object. Every read gives a value that the change changes.
KINDS = {
    'num': ('', ['var k: Int'], ['self.k = n'], '{x}.k', ['{x}.k = 3']),
    'big': ('', ['var k: Int', 'var a: [Int; 9]'],
            ['self.k = n', 'self.a = [n, n, n, n, n, n, n, n, n]'],
            '{x}.k * 10 + {x}.a[8]', ['{x}.k = 3', '{x}.a[8] = 5']),
    'str': ('', ['var k: Int', 'var s: String'], ['self.k = n', 'self.s = "text {n}"'],
            '{x}.k * 10 + {x}.s.len()', ['{x}.k = 3', '{x}.s = "a longer text {{{x}.k}}"']),
    'list': ('', ['var k: Int', 'var l: [Int]'], ['self.k = n', 'self.l = [n]'],
             '{x}.k * 10 + {x}.l[0]', ['{x}.k = 3']),
    'handle': ('object C {\n    val n: Int\n}\n', ['var k: Int', 'var r: shared C'],
               ['self.k = n', 'self.r = shared C(n)'],
               '{x}.k * 10 + {x}.r.n', ['{x}.k = 3', '{x}.r = shared C(7)']),
    'droppart': ('object Res {\n    val n: Int\n    drop { println("drop {self.n}") }\n}\n',
                 ['var k: Int', 'val d: Res'], ['self.k = n', 'self.d = Res(n)'],
                 '{x}.k * 10 + {x}.d.n', ['{x}.k = 3']),
    'dropown': ('', ['var k: Int'], ['self.k = n'], '{x}.k', ['{x}.k = 3']),
    'nocopypart': ('nocopy object N {\n    val n: Int\n}\n', ['var k: Int', 'val p: N'],
                   ['self.k = n', 'self.p = N(n)'], '{x}.k * 10 + {x}.p.n', ['{x}.k = 3']),
    'box': ('', ['var k: Int', 'var b: Box[Int]'], ['self.k = n', 'self.b = Box[Int](n)'],
            '{x}.k', ['{x}.k = 3']),
    'builder': ('', ['var k: Int', 'var b: StringBuilder'], ['self.k = n', 'self.b = StringBuilder()'],
                '{x}.k', ['{x}.k = 3']),
    'lock': ('', ['var k: Int', 'var b: Mutex[Int]'], ['self.k = n', 'self.b = Mutex(n)'],
             '{x}.k', ['{x}.k = 3']),
}
# What the read gives before the change (n = 1).
BEFORE = {'num': 1, 'big': 11, 'str': 16, 'list': 11, 'handle': 11, 'droppart': 11,
          'dropown': 1, 'nocopypart': 11, 'box': 1, 'builder': 1, 'lock': 1}

# A lambda bound to a name may not capture such a value (E0328).
NOT_CAPTURED = ('list', 'nocopypart', 'box', 'builder', 'lock')

BINDINGS = {
    'heap': ['var {v} = heap T(1)', 'defer free {v}'],
    'arena': ['var {v} = heap(in: ar) T(1)'],
    'captured': ['var {v} = heap T(1)', 'defer free {v}'],
}
# The way: {x} is the object, {L} a later operand that changes it and gives 1.
# The readings of `last` and `by_callee`, and of `receiver` (#2864), were right
# before.
WAYS = {
    'function': 'fn({x}, {L})',
    'between': 'three(run1(func() {{ }}), {x}, {L}, 2)',
    'twice': 'two({x}, {x}, {L})',
    'handed_on': 'via({x}, {L})',
    'nested': 'fn({x}, fn({x}, {L}))',
    'captured_by_callee': 'capt({x}, {L})',
    'method': 'w.m({x}, {L})',
    'readonly_method': 'w.rm({x}, {L})',
    'interface_method': 'pick(1).jm({x}, {L})',
    'interface_method_optional': 'pick(1).jo({x}, {L})',
    'init': 'K({x}, {L}).v',
    'optional': 'opt({x}, {L})',
    'interface_parameter': 'iface({x}, {L})',
    'function_value': 'fv({x}, {L})',
    'lambda': 'lam({x}, {L})',
    'function_value_optional': 'fo({x}, {L})',
    'receiver': '{x}.rk({L})',
    'receiver_by_type': 'T.rk({x}, {L})',
    'generic': 'gen({x}, {L})',
    'last': 'last({L}, {x})',
    'by_callee': 'calls({x}, func() {{ {C} }})',
}

COMMON = '''interface Jm {
    readonly func jm(x: T, y: Int) -> Int
    readonly func jo(x: T?, y: Int) -> Int
}
object JA impl Jm {
    val q: Int
    readonly func jm(x: T, y: Int) -> Int { return @X@ + y * 100 }
    readonly func jo(x: T?, y: Int) -> Int {
        if x == null { return 0 }
        return @X@ + y * 100
    }
}
object JB impl Jm {
    val q: Int
    readonly func jm(x: T, y: Int) -> Int { return y }
    readonly func jo(x: T?, y: Int) -> Int { return y }
}
object W {
    var w: Int
    init(n: Int) { self.w = n }
    func m(x: T, y: Int) -> Int {
        self.w += 1
        return val_of(x) + y * 100
    }
    readonly func rm(x: T, y: Int) -> Int { return @X@ + y * 100 }
}
object K {
    var v: Int
    init(x: T, y: Int) { self.v = @X@ + y * 100 }
}
func val_of(x: T) -> Int { return @X@ }
func run1(f: func() -> Void) -> Int {
    f()
    return 1
}
func pick(n: Int) -> Jm {
    if n == 1 { return JA(1) }
    return JB(1)
}
func fn(x: T, y: Int) -> Int { return @X@ + y * 100 }
func three(a: Int, x: T, y: Int, b: Int) -> Int { return @X@ + (a + y + b) * 100 }
func two(x: T, x2: T, y: Int) -> Int { return val_of(x) * 1000 + val_of(x2) + y * 100000 }
func via(x: T, y: Int) -> Int { return fn(x, y) }
func capt(x: T, y: Int) -> Int {
    val g = func() -> Int { return @X@ }
    return g() + y * 100
}
func opt(x: T?, y: Int) -> Int {
    if x == null { return 0 }
    return @X@ + y * 100
}
func iface(i: Ik, y: Int) -> Int { return i.ik() + y * 100 }
func gen[A: Ik](i: A, y: Int) -> Int { return i.ik() + y * 100 }
func last(y: Int, x: T) -> Int { return @X@ + y * 100 }
func calls(x: T, f: func() -> Void) -> Int {
    f()
    return @X@
}
'''


def program(kind, binding, ways):
    decls, fields, init, read, change = KINDS[kind]

    def lines(indent, texts):
        return ''.join(' ' * indent + t + '\n' for t in texts)

    # A type that implements an interface, given by value to a method of
    # another one, is a bug of its own (#3150), so the implementor is a
    # second type with the same fields where it is needed.
    out = decls + 'interface Ik { readonly func ik() -> Int }\n'
    for name in ('T', 'Ti'):
        out += f'object {name}{" impl Ik" if name == "Ti" else ""} {{\n' + lines(4, fields)
        out += '    init(n: Int) {\n' + lines(8, init) + '    }\n'
        if kind == 'dropown':
            out += '    drop { println("own {self.k}") }\n'
        r = read.format(x='self')
        out += f'    readonly func ik() -> Int {{ return {r} }}\n'
        out += f'    readonly func rk(y: Int) -> Int {{ return {r} + y * 100 }}\n}}\n'
    out += COMMON.replace('@X@', read.format(x='x'))
    if kind in NOT_CAPTURED:
        start = out.index('func capt(')
        out = out[:start] + out[out.index('func opt('):]
    calls = ''
    for way in ways:
        if way == 'captured_by_callee' and kind in NOT_CAPTURED:
            continue
        ty = 'Ti' if way in ('interface_parameter', 'generic') else 'T'
        for side in (binding, 'local'):
            v = 'z' + side[0]
            made = BINDINGS[side] if side != 'local' else ['var {v} = T(1)']
            body = ['val ar = Arena(4096)'] if side == 'arena' else []
            body += [t.format(v=v).replace('T(1)', ty + '(1)') for t in made]
            body += ['var w = W(0)',
                     'val fv: func(T, Int) -> Int = fn', 'val fo: func(T?, Int) -> Int = opt',
                     f'val lam = func(x: T, y: Int) -> Int {{ return {read.format(x="x")} + y * 100 }}']
            ch = '\n        '.join(c.format(x=v) for c in change)
            text = WAYS[way].format(x=v, L=f'run1(func() {{\n        {ch}\n    }})',
                                    C=f'\n        {ch}\n   ')
            # Both sides make the call in a lambda where the binding does.
            if binding == 'captured':
                body += ['var res = 0', f'val done = run1(func() {{ res = {text} }})']
            else:
                body += [f'val res = {text}']
            body += [f'println("{way} {{res}} now {{{v}.ik()}}")']
            out += f'func {way}_{side}() {{\n' + lines(4, body) + '}\n'
            calls += f'    println("= {way} {side}")\n    {way}_{side}()\n'
    return out + 'func main() {\n' + calls + '}\n'


def call(cmd, cwd):
    try:
        return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                              errors='replace', timeout=300, cwd=cwd,
                              env=dict(os.environ, IRON_OFFLINE='1'))
    except subprocess.TimeoutExpired as e:
        return subprocess.CompletedProcess(cmd, 124, str(e.stdout or ''))


def run_program(args, root, kind, binding, ways):
    where = os.path.join(root, '-'.join([kind, binding] + (list(ways) if len(ways) == 1 else [])))
    os.makedirs(where, exist_ok=True)
    path = os.path.join(where, 'p.iron')
    with open(path, 'w') as f:
        f.write(program(kind, binding, ways))
    ironc = os.path.abspath(args.ironc)
    for cmd in ([ironc, 'check', '--borrow-check=off', path], [ironc, 'build', '--borrow-check=off', path, '-o', 'p']):
        r = call(cmd, where)
        if r.returncode != 0:
            return [f'{cmd[1]} fails:\n' + '\n'.join(
                t for t in r.stdout.splitlines() if 'error' in t)[:1500]]
    cmd = ['./p'] if args.no_valgrind else ['valgrind', '-q', '--error-exitcode=99', './p']
    r = call(cmd, where)
    if r.returncode != 0:
        return [f'rc {r.returncode}:\n{r.stdout[-1500:]}']
    said, key = {}, None
    for t in r.stdout.splitlines():
        if t.startswith('= '):
            key = tuple(t.split()[1:])
            said[key] = []
        else:
            said[key].append(t)
    bad = []
    for way in ways:
        if way == 'captured_by_callee' and kind in NOT_CAPTURED:
            continue
        got, local = said.get((way, binding)), said.get((way, 'local'))
        # (what is dropped in an arena is not: compare the results only)
        if binding == 'arena' and got and local:
            got, local = [[t for t in s if t.startswith(way)] for s in (got, local)]
        if not local or got != local:
            bad.append(f'{way}: {got}, a local {local}')
        elif way == 'function' and not any(
                t.startswith(f'function {BEFORE[kind] + 100} ') for t in local):
            bad.append(f'function: the local gives {local}, expected {BEFORE[kind] + 100}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--no-valgrind', action='store_true')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    if not args.no_valgrind and not shutil.which('valgrind'):
        print('heap_argument_matrix SKIPPED: no valgrind')
        return 0
    if args.expect_broken and not args.only:
        args.only = 'num-heap'
    ways = tuple(w for w in WAYS if args.only == w) or tuple(WAYS)
    todo = [(k, b, w) for k, b in itertools.product(KINDS, BINDINGS)
            if ways != tuple(WAYS) or args.only in f'{k}-{b}'
            for w in ([(one,) for one in ways] if args.expect_broken else [ways])]
    root = args.keep or tempfile.mkdtemp(prefix='heap_argument_')
    bad = 0
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            jobs = [(t, pool.submit(run_program, args, root, *t)) for t in todo]
            for (kind, binding, given), job in jobs:
                for why in job.result():
                    bad += 1
                    print(f'FAIL {kind}-{binding} {given[0] if len(given) == 1 else ""}: {why}')
    finally:
        if not args.keep:
            shutil.rmtree(root, ignore_errors=True)
    if args.expect_broken:
        print(f'heap_argument_matrix: {bad} of {len(todo)} programs fail')
        return 0 if bad else 1
    if bad or not todo:
        print(f'heap_argument_matrix: {bad} cells FAILED')
        return 1
    print(f'heap_argument_matrix OK: {len(todo)} programs of {len(ways)} ways')
    return 0


if __name__ == '__main__':
    sys.exit(main())
