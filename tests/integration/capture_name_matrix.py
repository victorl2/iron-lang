#!/usr/bin/env python3
"""A captured variable beside a variable of the same name in a function the
body calls (#3149).

A small pure function is inlined into the lambda, task or parallel `for`
that calls it, and the slots of its parameters and locals come with it. A
capture was found by its name, so a parameter `z` was taken for a captured
`z`: the call wrote its argument into the captured variable, or the C did
not compile where the types differ.

  body     arg      a lambda given to a function that calls it
           bound    a lambda bound to a name and called
           nested   a lambda inside a lambda
           made     a lambda a function returned, called twice
           stage    the lambda of a list stage
           spawn    a task that is awaited
           pfor     a parallel `for`
  captured Int, Float, Bool, String, an object, a list (not in `bound` and
           `made`: E0328, the closure only borrows it), an optional
  use      write    the body assigns the variable before the calls, and it is
                    read in the body and after it (not in a task or a
                    parallel `for`: a `var` they capture is refused)
           read     a `val`, read after the calls
  callee   what in the called function is named as the captured variable:
           first    its first parameter      second   its second parameter
           float    a Float parameter        object   an object parameter
           local    a `val`                  changed  a `var` it assigns
           branch   a parameter of a function that returns in two places
           through  a parameter of a function called by an inlined one
           method   a parameter of a method  loop     the call is in a loop

Every program must print what this script computes without the checker, with
--no-optimize and with --debug.

Usage: capture_name_matrix.py IRONC [--jobs N] [--only SUBSTRING] [--keep DIR]
       [--expect-broken]
--expect-broken: for a compiler without the fix; counts the programs that
fail and fails if none is found.
"""
import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

BODIES = ('arg', 'bound', 'nested', 'made', 'stage', 'spawn', 'pfor')
MODES = ((), ('--no-optimize',), ('--debug',))

# kind: (type, first value, value the body assigns, how it is read, prints)
KINDS = {
    'int': ('Int', '5', '3', '{z}', '5', '3'),
    'float': ('Float', '5.5', '3.25', '{z}', '5.5', '3.25'),
    'bool': ('Bool', 'false', 'true', '{z}', 'false', 'true'),
    'string': ('String', '"five {1}"', '"three {1}"', '{z}', 'five 1', 'three 1'),
    'object': ('Pair', 'Pair(5, 6)', 'Pair(3, 4)', '{z.a} {z.b}', '5 6', '3 4'),
    'list': ('[Int]', '[5, 6]', '[3, 4, 9]', '{z.len()} {z[0]}', '2 5', '3 3'),
    'optional': ('Int?', 'maybe(5)', 'maybe(3)', '{known(z)}', '5', '3'),
}

PRELUDE = '''object Pair {
    val a: Int
    val b: Int
    readonly func scaled(z: Int) -> Int { return self.a * 100 + z }
}
func maybe(n: Int) -> Int? {
    if n > 100 { return null }
    return n
}
func known(n: Int?) -> Int {
    if n == null { return 0 }
    return n
}
func run(f: func() -> Void) { f() }
func first(z: Int, b: Int) -> Int { return z * 10 + b }
func second(a: Int, z: Int) -> Int { return a * 10 + z }
func half(z: Float) -> Float { return z * 0.5 }
func sum(z: Pair) -> Int { return z.a * 10 + z.b }
func local(a: Int) -> Int {
    val z = a * 7
    return z + 1
}
func changed(a: Int) -> Int {
    var z = a
    z = z * 2
    z += 1
    return z
}
func branch(z: Int) -> Int {
    if z > 7 { return z - 7 }
    return z + 7
}
func through(a: Int) -> Int { return second(a, a + 1) }
'''

CALLS = {
    'first': ('first(7, 2)', '72'),
    'second': ('second(7, 2)', '72'),
    'float': ('half(9.0)', '4.5'),
    'object': ('sum(p)', '89'),
    'local': ('local(4)', '29'),
    'changed': ('changed(4)', '9'),
    'branch': ('branch(8)', '1'),
    'through': ('through(8)', '89'),
    'method': ('p.scaled(6)', '806'),
}


def wrap(body, inner, n):
    """The statements of one body around `inner`."""
    lines = ['    ' + line for line in inner]
    if body == 'arg':
        return ['run(func() {'] + lines + ['})']
    if body == 'bound':
        return [f'val f{n} = func() {{'] + lines + ['}', f'f{n}()']
    if body == 'nested':
        return ['run(func() {', '    run(func() {'] + ['    ' + l for l in lines] + ['    })', '})']
    if body == 'stage':
        return [f'val one{n} = [1]', f'one{n}.forEach(func(e{n}: Int) {{'] + lines + ['})']
    if body == 'spawn':
        return [f'val t{n} = spawn("t{n}") {{'] + lines + ['    return 1', '}', f'val r{n} = await t{n}']
    return [f'for i{n} in range(1) parallel {{'] + lines + ['}']


def program(body, use, kind):
    ty, old, new, read, old_text, new_text = KINDS[kind]
    write = use == 'write'
    now = new_text if write else old_text
    funcs, main, expected = [], [], []
    for name, (call, value) in list(CALLS.items()) + [('loop', (None, None))]:
        inner = [f'z = {new}'] if write else []
        if name == 'loop':
            inner += ['var total = 0', 'for k in range(3) {',
                      '    total += second(k, 1)', '}',
                      f'println("loop {{total}} {read}")']
            said = f'loop 33 {now}'
        else:
            inner += [f'val r = {call}', f'println("{name} {{r}} {read}")']
            said = f'{name} {value} {now}'
        head = [f'{"var" if write else "val"} z: {ty} = {old}', 'val p = Pair(8, 9)']
        if body == 'made':
            funcs.append([f'func make_{name}() -> func() -> Void {{'] +
                         ['    ' + l for l in head] + ['    return func() {'] +
                         ['        ' + l for l in inner] + ['    }', '}'])
            main += [f'val g_{name} = make_{name}()', f'g_{name}()', f'g_{name}()']
            expected += [said, said]
            continue
        funcs.append([f'func case_{name}() {{'] +
                     ['    ' + l for l in head + wrap(body, inner, 0) +
                      [f'println("after {read}")']] + ['}'])
        main.append(f'case_{name}()')
        expected += [said, f'after {now}']
    source = PRELUDE + ''.join('\n'.join(f) + '\n' for f in funcs)
    return source + 'func main() {\n' + ''.join(f'    {l}\n' for l in main) + '}\n', expected


# name: (source, printed lines)
EXTRA = {
    # the program of the issue
    'issue': ('''func run1(f: func() -> Void) -> Int {
    f()
    return 1
}
func three(a: Int, z: Int) -> Int { return a * 10 + z }
func main() {
    var z = 5
    run1(func() {
        z = 3
        val r = three(1, 2)
        println("in {r} {z}")
    })
    println("after {z}")
}
''', ['in 12 3', 'after 3']),
    # two captures and a function that names them the other way round
    'swapped': ('''func run(f: func() -> Void) { f() }
func diff(b: Int, a: Int) -> Int { return b * 10 + a }
func main() {
    var a = 1
    var b = 2
    run(func() {
        a += 10
        b += 20
        println("{diff(a, b)} {a} {b}")
        println("{diff(b, a)} {a} {b}")
    })
    println("{a} {b}")
}
''', ['132 11 22', '231 11 22', '11 22']),
    # a local of the body that hides the capture, and an inlined parameter
    'hidden': ('''func run(f: func() -> Void) { f() }
func second(a: Int, z: Int) -> Int { return a * 10 + z }
func main() {
    var z = 5
    run(func() {
        z += 1
        if z > 0 {
            val z = second(z, 4)
            println("{z} {second(1, 2)}")
        }
        println("{z}")
    })
    println("{z}")
}
''', ['64 12', '6', '6']),
    # a counter that lives in its closure
    'counter': ('''func add(n: Int, by: Int) -> Int { return n + by }
func counter() -> func() -> Int {
    var n = 0
    return func() -> Int {
        n = add(n, 1) + add(10, 0) - 10
        return n
    }
}
func main() {
    val c = counter()
    val d = counter()
    println("{c()} {c()} {d()} {c()}")
}
''', ['1 2 1 3']),
}


def run(cmd, cwd):
    p = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       timeout=300, text=True, errors='replace')
    return p.returncode, p.stdout


def check(ironc, root, name, source, expected):
    """The failures of one program, as a list of texts."""
    failed = []
    for i, mode in enumerate(MODES):
        d = os.path.join(root, f'{name}.{i}')
        os.makedirs(d)
        with open(os.path.join(d, 'p.iron'), 'w') as f:
            f.write(source)
        label = f'{name} {" ".join(mode) or "default"}'
        code, out = run([ironc, 'build', '--borrow-check=off', *mode, 'p.iron', '-o', 'p'], d)
        if code != 0:
            error = [l for l in out.splitlines() if 'error' in l]
            failed.append(f'{label}: does not build: {(error or [out[-300:]])[0]}')
            continue
        code, out = run(['./p'], d)
        got = out.splitlines()
        if code != 0 or got != expected:
            at = next((k for k, (g, e) in enumerate(zip(got, expected)) if g != e),
                      min(len(got), len(expected)))
            failed.append(f'{label}: exit {code}, line {at + 1}: '
                          f'printed {got[at:at + 1]}, wanted {expected[at:at + 1]}')
    return failed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('--jobs', type=int, default=4)
    ap.add_argument('--only', default='')
    ap.add_argument('--keep')
    ap.add_argument('--expect-broken', action='store_true')
    args = ap.parse_args()
    cells = {f'{b}_{u}_{k}': program(b, u, k)
             for b in BODIES for u in ('write', 'read') for k in KINDS
             if not (u == 'write' and b in ('spawn', 'pfor')) and not (k == 'list' and b in ('bound', 'made'))}
    cells.update(EXTRA)
    cells = {n: c for n, c in cells.items() if args.only in n}
    root = args.keep or tempfile.mkdtemp(prefix='capture_name_')
    ironc = os.path.abspath(args.ironc)
    failed, broken = [], 0
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            for r in pool.map(lambda c: check(ironc, root, c[0], *c[1]), cells.items()):
                failed += r
                broken += bool(r)
    finally:
        if not args.keep:
            shutil.rmtree(root, ignore_errors=True)
    for f in failed:
        print(f)
    print(f'{len(cells)} programs in {len(MODES)} modes, {broken} programs with a failure')
    ok = cells and (broken if args.expect_broken else not broken)
    print('capture_name_matrix ' + ('OK' if ok else 'FAILED'))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
