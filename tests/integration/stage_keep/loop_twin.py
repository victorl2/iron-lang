#!/usr/bin/env python3
"""A list stage over an array beside the `for` loop it stands for (#2670).

Random programs over a fixed array or a bounded vector. In each round the
function of a `forEach` (or a `map`, or a `reduce`) reads its element, runs
one or two random changes through a function value, reads the element again
and prints both. The twin of the program is the same with a `for` loop in
the place of the stage. Each is built without the checker and run under
valgrind. The stage

  - never makes a memory error and loses no memory when it ends normally;
  - prints what the loop prints, as far as both run;
  - ends normally where the loop does. (The loop stops at a `pop()` of an
    element it holds by its place, which a stage lets go.)

  loop_twin.py IRONC WORKDIR [-j N] [--count N] [--seed N] [--keep]
"""
import os
import random
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
var drops = 0
interface Gate {
    readonly func size() -> Int
    func grow()
}
object Open impl Gate {
    var t: String
    init(i: Int) { self.t = name(i) }
    readonly func size() -> Int { return self.t.upper().len() }
    func grow() { self.t = self.t + "!" }
}
object Wax { val a: Int }
//iron:noborrow
func wax(b: Box[Wax]) -> Int { return b.unwrap().a }
object Sealed impl Gate {
    var t: String
    var b: Box[Wax]
    init(i: Int) {
        self.t = name(i)
        self.b = Box(Wax(i))
    }
    readonly func size() -> Int { return self.t.upper().len() + wax(self.b) * 100 }
    func grow() { self.t = self.t + "??" }
}
object Wide impl Gate {
    var t: String
    var v: [Int]
    var a: Int
    var b: Int
    var c: Int
    var d: Int
    init(i: Int) {
        self.t = name(i)
        self.v = [i, i + 1]
        self.a = i
        self.b = i
        self.c = i
        self.d = i
    }
    readonly func size() -> Int { return self.t.upper().len() + self.v[1] * 100 + self.d }
    func grow() { self.d = self.d + 1 }
}
enum Tree { Leaf(String), Fork(Tree, Tree) }
func tree_len(t: Tree) -> Int {
    match t {
        Tree.Leaf(s) -> { return s.upper().len() }
        Tree.Fork(l, r) -> { return tree_len(l) * 100 + tree_len(r) }
    }
    return 0
}
object Keeper {
    var gate: Gate
    var tag: String
    init(i: Int) {
        self.gate = gate(i)
        self.tag = name(i)
    }
}
object Mixed {
    var gate: Gate
    var tree: Tree
    var b: Box[Int]
    init(i: Int) {
        self.gate = gate(i)
        self.tree = tree(i)
        self.b = Box(i)
    }
}
object Dropped {
    var gate: Gate
    var n: Int
    init(i: Int) {
        self.gate = gate(i)
        self.n = i
    }
    drop { drops += 1 }
}
object Plain {
    var tag: String
    var v: [String]
    init(i: Int) {
        self.tag = name(i)
        self.v = [name(i)]
    }
}
func gate(i: Int) -> Gate {
    if i % 3 == 0 { return Open(i) }
    if i % 3 == 1 { return Sealed(i) }
    return Wide(i)
}
func tree(i: Int) -> Tree {
    if i % 2 == 0 { return Tree.Leaf(name(i)) }
    return Tree.Fork(Tree.Leaf(name(i)), Tree.Leaf("t{i}"))
}
func nop() { }
var hook: func() -> Void = nop
'''
# element type: its maker, how it is read, and what changes a part of `@`
KINDS = {
    'Gate': ('gate(#)', 'p.size()', ['@.grow()']),
    'Tree': ('tree(#)', 'tree_len(p)', []),
    'Keeper': ('Keeper(#)', 'p.gate.size() * 1000 + p.tag.upper().len()',
               ['@.gate = gate(#)', '@.tag = name(#)', '@.gate.grow()']),
    'Mixed': ('Mixed(#)', 'p.gate.size() * 1000 + tree_len(p.tree)',
              ['@.gate = gate(#)', '@.tree = tree(#)', '@.gate.grow()']),
    'Dropped': ('Dropped(#)', 'p.gate.size() * 1000 + p.n', ['@.gate = gate(#)', '@.n = #']),
    'Plain': ('Plain(#)', 'p.v[0].upper().len() * 1000 + p.tag.upper().len()', ['@.tag = name(#)']),
}


def generate(seed):
    """The program with the stage and the one with the loop."""
    r = random.Random(seed)
    typ = r.choice(list(KINDS))
    make, read, parts = KINDS[typ]
    mk = lambda: make.replace('#', str(r.randrange(200)))
    bounded = r.random() < 0.5
    n = r.randrange(2, 5)
    form = f'[{typ}; <=6]' if bounded else f'[{typ}; {n}]'
    place, decl = r.choice([
        ('xs', f'var xs: {form} = @INIT@\n'),
        ('h.xs', f'object Holder {{\n    var xs: {form}\n    init() {{ self.xs = @INIT@ }}\n}}\nvar h = Holder()\n'),
        ('k.xs', f'object Holder {{\n    var xs: {form}\n    init() {{ self.xs = @INIT@ }}\n}}\n'
                 'var k = shared Holder()\n'),
        ('hs[0].xs', f'object Holder {{\n    var xs: {form}\n    init() {{ self.xs = @INIT@ }}\n}}\n'
                     'var hs: [Holder] = [Holder()]\n'),
    ])
    init = '[]' if bounded else '[' + ', '.join(mk() for _ in range(n)) + ']'
    out = [HEAD, decl.replace('@INIT@', init), f'var spare: {typ} = {mk()}\nvar at = 0\n']
    changes = []
    for _ in range(r.randrange(1, 4)):
        i = r.randrange(n)
        el = f'{place}[{i}]'
        what = ([f'{el} = {mk()}'] * 3 +
                [p.replace('@', el).replace('#', str(r.randrange(200))) for p in parts])
        if bounded:
            what += [f'if {place}.len() < 6 {{ {place}.push({mk()}) }}',
                     f'if {place}.len() > {i} {{ {place}.pop() }}',
                     f'if {place}.len() > {i} {{ spare = {place}.pop() }}', f'{place}.reverse()']
        else:
            what += [f'{place} = [' + ', '.join(mk() for _ in range(n)) + ']']
        if place == 'k.xs' and not bounded:
            what.append('k = shared Holder()')
        if place == 'hs[0].xs':
            what.append('for i in range(20) { hs.push(Holder()) }')
        stmt = r.choice(what)
        if bounded and f'{place}[' in stmt:
            stmt = f'if {place}.len() > {i} {{ {stmt} }}'
        changes.append((r.randrange(n), stmt))
    out.append('func change() {\n' + ''.join(f'    if at == {a} {{ {s} }}\n' for a, s in changes) +
               '    at += 1\n}\n')
    stage = r.choice(['forEach', 'forEach', 'map', 'reduce'])
    body = [f'print("{{{read}}} ")', 'hook()', f'println("{{{read}}}")']
    lines = '\n        '.join(body)
    fill = ''.join(f'    {place}.push({mk()})\n' for _ in range(n)) if bounded else ''
    main = f'func main() {{\n{fill}    hook = change\n'
    run = {
        'forEach': f'    {place}.forEach(func(p: {typ}) {{\n        {lines}\n    }})\n',
        'map': f'    val r = {place}.map(func(p: {typ}) -> Int {{\n        {lines}\n        return at\n    }})\n'
               '    println("{r.len()} {r[0]}")\n',
        'reduce': f'    val r = {place}.reduce("", func(a: String, p: {typ}) -> String {{\n        {lines}\n'
                  '        return a + "x"\n    })\n    println("{r}")\n',
    }[stage]
    loop = {
        'forEach': f'    for p in {place} {{\n        {lines}\n    }}\n',
        'map': f'    var r: [Int] = []\n    for p in {place} {{\n        {lines}\n        r.push(at)\n    }}\n'
               '    println("{r.len()} {r[0]}")\n',
        'reduce': f'    var r = ""\n    for p in {place} {{\n        {lines}\n        r = r + "x"\n    }}\n'
                  '    println("{r}")\n',
    }[stage]
    tail = f'    for p in {place} {{ println("{{{read}}}") }}\n    println("end")\n}}\n'
    return ''.join(out) + main + run + tail, ''.join(out) + main + loop + tail


def run(ironc, work, name, text):
    """(verdict, output): clean, stopped:<message>, memory, build or failed."""
    src, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + '.bin')
    with open(src, 'w') as f:
        f.write(text)
    b = subprocess.run([ironc, 'build', '--borrow-check=off', src, '-o', exe], cwd=work,
                       capture_output=True, text=True)
    if b.returncode != 0:
        return 'build', (b.stdout + b.stderr)[-1500:]
    v = subprocess.run(['valgrind', '-q', '--leak-check=full', '--errors-for-leak-kinds=definite,indirect',
                        '--show-leak-kinds=definite,indirect', exe], cwd=work, capture_output=True, text=True)
    os.remove(exe)
    stopped = v.returncode in (134, -6)
    # A program that is stopped keeps what it had.
    if any(w in v.stderr for w in ('Invalid ', 'uninitialised', 'Mismatched')) or (
            not stopped and '==' in v.stderr):
        return 'memory', v.stdout + v.stderr[-2500:]
    if stopped:
        said = [line for line in v.stderr.splitlines() if line.startswith('iron: ')]
        return 'stopped: ' + (said[0] if said else '?'), v.stdout
    return ('clean' if v.returncode == 0 else f'failed {v.returncode}'), v.stdout


def one(ironc, work, seed, keep):
    stage, loop = generate(seed)
    a, out_a = run(ironc, work, f's{seed}', stage)
    b, out_b = run(ironc, work, f'l{seed}', loop)
    bad = None
    if a in ('memory', 'build') or a.startswith('failed'):
        bad = f'the stage: {a}\n{out_a}'
    elif b == 'build':
        bad = f'the loop: {b}\n{out_b}'
    elif b == 'clean' and a != 'clean':
        bad = f'the stage {a}, the loop runs\n{out_a}'
    else:
        # What both wrote before the first of them stopped.
        x, y = out_a.splitlines(), out_b.splitlines()
        k = min(len(x), len(y)) - (0 if a == b == 'clean' else 1)
        if (a == b == 'clean' and x != y) or x[:max(k, 0)] != y[:max(k, 0)]:
            bad = f'the stage wrote\n{out_a}\nthe loop\n{out_b}'
    if not keep and not bad:
        for n in (f's{seed}', f'l{seed}'):
            os.remove(os.path.join(work, n + '.iron'))
    return seed, a.split(':')[0], b.split(':')[0], bad


def main():
    args, opts = sys.argv[1:], {'-j': 4, '--count': 60, '--seed': 1}
    pos, keep, i = [], False, 0
    while i < len(args):
        if args[i] in opts:
            opts[args[i]] = int(args[i + 1])
            i += 2
        elif args[i] == '--keep':
            keep = True
            i += 1
        else:
            pos.append(args[i])
            i += 1
    if len(pos) != 2:
        print(__doc__)
        return 2
    if subprocess.run(['sh', '-c', 'command -v valgrind'], capture_output=True).returncode != 0:
        print('stage_loop_twin SKIPPED (no valgrind)')
        return 0
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    os.makedirs(work, exist_ok=True)
    seeds = range(opts['--seed'], opts['--seed'] + opts['--count'])
    with ThreadPoolExecutor(max_workers=opts['-j']) as pool:
        results = list(pool.map(lambda s: one(ironc, work, s, keep), seeds))
    counts, bad = {}, 0
    for seed, a, b, why in results:
        counts[(a, b)] = counts.get((a, b), 0) + 1
        if why:
            bad += 1
            print(f'FAIL seed {seed}: {why}')
    said = ', '.join(f'{v} stage {a} loop {b}' for (a, b), v in sorted(counts.items()))
    print(f'stage_loop_twin {"FAILED" if bad else "OK"} ({len(results)} pairs: {said})')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
