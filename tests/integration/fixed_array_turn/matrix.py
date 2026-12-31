#!/usr/bin/env python3
"""A turn of a parallel `for` touches its own element of a fixed array only (#2418).

An array of fixed size and a bounded vector keep their elements in
themselves. Generated code used to copy the whole array (or the object
that holds it) into a temporary to read one element, also to read the
element an assignment replaces, so every turn of a parallel `for` read the
elements the other turns were writing: a data race in a program the thread
rule accepts in every mode (manual 7.4: `xs[i]` with `i` the loop variable
is the turn's own element). For an array captured by the turn the read of
an element did not compile in C at all (#2428).

This writes one program for every combination that makes sense of

  place   where the array is and how the turn reaches it: a local, a
          parameter, a `var` parameter, a field of `self`, a field of a
          local object, a field of an object in a field, a global, a
          local bounded vector, a local the turn reads through a task's
          closure (`spawn`)
  kind    the element type: Int, String, [Int], an object with a String,
          [Int; 4]
  access  what each turn does with its own element, many times: assign
          it, read it, read and assign it, assign it from itself, write
          a field of it, call a mutating method on it, lend it to a `var`
          parameter, write an element of it

and requires of each that `check` accepts it in the three modes, that it
builds with the thread sanitizer at -O0 (where no copy is optimised away)
and runs without a report, and that it prints what the same program
without `parallel` prints in a default build.

Two groups are rejected today and may stay so (may_be_rejected): a turn
that writes its element of a global, which the thread rule rejects where
it is applied (E0380 with --borrow-check=on and strict) and the default
mode accepts, and a turn that writes a field or an element of its own
element (`xs[i].v = k`, `xs[i][0] = k`: E0208 in every mode). What the
default mode accepts is built and has to run clean like the rest
(`clean-off-only`).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts]

--stride N takes every Nth program (the test suite runs one in five; run
the whole matrix by hand when the lowering of an element access or the
values the C emitter folds into their use change).

--expect-open is for a compiler from before the fix: a program that
races or does not build is counted and is no failure. --verdicts prints
the verdict of every program, to compare two compilers.
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

N = 8
ROUNDS = 3000

HEAD = '''object Cell {
    var v: Int
    var name: String
    init(v: Int, name: String) {
        self.v = v
        self.name = name
    }
    func bump(by: Int) {
        self.v = self.v + by
        self.name = "b{by}"
    }
}

'''

# kind: type, initial element, new element from `k`, a number read from element E
KINDS = {
    'int':    ('Int', '0', 'k', 'E'),
    'string': ('String', '"a"', '"k{k}"', 'E.len()'),
    'list':   ('[Int]', '[1, 2]', '[k, k]', 'E[0]'),
    'cell':   ('Cell', 'Cell(1, "a")', 'Cell(k, "k{k}")', 'E.v + E.name.len()'),
    'row':    ('[Int; 4]', '[0, 0, 0, 0]', '[k, k, k, k]', 'E[1]'),
}

SETTERS = {
    'int': 'func put(var c: Int, k: Int) { c = k }\n\n',
    'string': 'func put(var c: String, k: Int) { c = "k{k}" }\n\n',
    'list': 'func put(var c: [Int], k: Int) { c = [k, k] }\n\n',
    'cell': 'func put(var c: Cell, k: Int) { c = Cell(k, "k{k}") }\n\n',
    'row': 'func put(var c: [Int; 4], k: Int) { c = [k, k, k, k] }\n\n',
}


def accesses(kind):
    """name -> statements of one round; E is the turn's element, k the round."""
    _, _, new, read = KINDS[kind]
    a = {
        'assign': ['E = %s' % new],
        'read': ['t = t + %s' % read],
        'read_assign': ['t = t + %s' % read, 'E = %s' % new],
        'lend': ['put(E, k)'],
    }
    if kind == 'int':
        a['from_self'] = ['E = E + k']
    if kind == 'string':
        a['from_self'] = ['E = "{E.len()}x"']
    if kind == 'list':
        a['from_self'] = ['E = [E[0] + 1, k]']
        a['inner'] = ['E[0] = k']
        a['method'] = ['E.push(k)', 'if E.len() > 8 { E.clear() }']
    if kind == 'cell':
        a['from_self'] = ['E = Cell(E.v + 1, E.name)']
        a['field'] = ['E.v = k', 'E.name = "f{k}"']
        a['method'] = ['E.bump(k)']
    if kind == 'row':
        a['from_self'] = ['E = [E[3], k, k, k]']
        a['inner'] = ['E[2] = k', 'E[3] = E[2] + 1']
    return a


PLACES = ['local', 'param', 'var_param', 'self_field', 'local_field', 'nested_field',
          'global', 'bounded', 'task']


def literal(kind):
    return '[' + ', '.join([KINDS[kind][1]] * N) + ']'


def turn(place_expr, kind, access, par, indent):
    pad = ' ' * indent
    body = [s.replace('E', place_expr + '[i]') for s in accesses(kind)[access]]
    # (`E` is a whole word in every statement above: no name holds a capital E)
    lines = [pad + 'for i in range(%d)%s {' % (N, ' parallel' if par else ''),
             pad + '    var k = 0',
             pad + '    var t = 0',
             pad + '    while k < %d {' % ROUNDS]
    lines += [pad + '        ' + s for s in body]
    lines += [pad + '        k = k + 1',
              pad + '    }',
              pad + '    if t < 0 { println("never") }',
              pad + '}']
    return '\n'.join(lines) + '\n'


def total(place_expr, kind, indent):
    pad = ' ' * indent
    read = KINDS[kind][3].replace('E', place_expr + '[j]')
    return (pad + 'var sum = 0\n' + pad + 'for j in range(%d) { sum = sum + %s }\n' % (N, read) +
            pad + 'println("{sum}")\n')


def program(place, kind, access, par):
    ty = KINDS[kind][0]
    arr_t = '[%s; %s%d]' % (ty, '<=' if place == 'bounded' else '', N)
    src = HEAD + (SETTERS[kind] if access == 'lend' else '')
    lit = literal(kind)
    if place in ('local', 'bounded'):
        src += ('func main() {\n    var xs: %s = %s\n' % (arr_t, lit) +
                turn('xs', kind, access, par, 4) + total('xs', kind, 4) + '}\n')
    elif place in ('param', 'var_param'):
        if place == 'param' and access != 'read':
            return None    # a parameter that is not `var` is not written
        src += ('func run(%sxs: %s) {\n' % ('var ' if place == 'var_param' else '', arr_t) +
                turn('xs', kind, access, par, 4) + total('xs', kind, 4) + '}\n\n' +
                'func main() {\n    var xs: %s = %s\n    run(xs)\n' % (arr_t, lit) +
                total('xs', kind, 4).replace('println("{sum}")', 'println("after {sum}")') + '}\n')
    elif place == 'self_field':
        src += ('object Holder {\n    var xs: %s\n    var scale: Int\n' % arr_t +
                '    init() {\n        self.xs = %s\n        self.scale = 3\n    }\n' % lit +
                '    func run() {\n' + turn('self.xs', kind, access, par, 8) +
                total('self.xs', kind, 8) + '        println("{self.scale}")\n    }\n}\n\n' +
                'func main() {\n    var h = Holder()\n    h.run()\n' + total('h.xs', kind, 4) + '}\n')
    elif place == 'local_field':
        src += ('object Holder {\n    var xs: %s\n    var scale: Int\n' % arr_t +
                '    init() {\n        self.xs = %s\n        self.scale = 3\n    }\n}\n\n' % lit +
                'func main() {\n    var h = Holder()\n' + turn('h.xs', kind, access, par, 4) +
                total('h.xs', kind, 4) + '    println("{h.scale}")\n}\n')
    elif place == 'nested_field':
        src += ('object Inner {\n    var xs: %s\n    var n: Int\n' % arr_t +
                '    init() {\n        self.xs = %s\n        self.n = 1\n    }\n}\n\n' % lit +
                'object Holder {\n    var inner: Inner\n    var scale: Int\n' +
                '    init() {\n        self.inner = Inner()\n        self.scale = 3\n    }\n}\n\n' +
                'func main() {\n    var h = Holder()\n' + turn('h.inner.xs', kind, access, par, 4) +
                total('h.inner.xs', kind, 4) + '    println("{h.scale + h.inner.n}")\n}\n')
    elif place == 'global':
        src += ('var gxs: %s = %s\n\n' % (arr_t, lit) +
                'func main() {\n' + turn('gxs', kind, access, par, 4) + total('gxs', kind, 4) + '}\n')
    elif place == 'task':
        if access != 'read':
            return None    # a task shares what it captures read-only
        read = KINDS[kind][3].replace('E', 'xs[i]')
        src += ('func main() {\n    val xs: %s = %s\n' % (arr_t, lit) +
                '    val a = spawn("a") {\n        var t = 0\n' +
                '        for i in range(%d) { t = t + %s }\n        return t\n    }\n' % (N, read) +
                '    var u = 0\n    for i in range(%d) { u = u + %s }\n' % (N, read) +
                '    val r = await a\n    println("{r + u}")\n}\n')
    return src


def cases():
    out = []
    for place in PLACES:
        for kind in KINDS:
            for access in accesses(kind):
                if program(place, kind, access, True) is None:
                    continue
                out.append((place, kind, access))
    return out


def may_be_rejected(case):
    place, kind, access = case
    if access in ('inner', 'field'):
        return True
    return place == 'global' and access != 'read'


def run(cmd, cwd, env=None, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, timeout=timeout,
                           stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout.decode(errors='replace'), p.stderr.decode(errors='replace')
    except subprocess.TimeoutExpired:
        return -999, '', 'timeout'


def one(args):
    ironc, work, case = args
    place, kind, access = case
    name = '%s_%s_%s' % case
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'par.iron'), 'w') as f:
        f.write(program(place, kind, access, True))
    with open(os.path.join(d, 'ser.iron'), 'w') as f:
        f.write(program(place, kind, access, place == 'task'))
    rc, out, err = run([ironc, 'check', 'par.iron', '--borrow-check=off'], d, timeout=120)
    if rc != 0:
        return name, 'rejected', (out + err)[-600:]
    clean = 'clean'
    for mode in ('--borrow-check=on', '--borrow-check=strict'):
        rc, out, err = run([ironc, 'check', 'par.iron', mode], d, timeout=120)
        if rc != 0 and not may_be_rejected(case):
            return name, 'rejected', (out + err)[-600:]
        if rc != 0:
            # The build without the checker accepts it, so what it runs must be clean.
            clean = 'clean-off-only'
    rc, out, err = run([ironc, 'build', 'ser.iron', '--borrow-check=off', '-o', 'ser'], d)
    if rc != 0:
        return name, 'serial-build-failed', err[-600:]
    rc, want, err = run(['./ser'], d, timeout=120)
    if rc != 0:
        return name, 'serial-run-failed', (want + err)[-600:]
    env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0',
               TSAN_OPTIONS='halt_on_error=0 exitcode=0 ' + os.environ.get('TSAN_OPTIONS', ''))
    rc, out, err = run([ironc, 'build', 'par.iron', '--borrow-check=off', '-o', 'par'], d, env=env)
    if rc != 0:
        return name, 'build-failed', err[-600:]
    rc, got, err = run(['./par'], d, env=env, timeout=300)
    if 'WARNING: ThreadSanitizer' in err or 'WARNING: ThreadSanitizer' in got:
        return name, 'race', err[:1500]
    if rc != 0:
        return name, 'run-failed', (got + err)[-600:]
    if got != want:
        return name, 'wrong-output', 'serial: %r\nparallel: %r' % (want, got)
    return name, clean, ''


PROBE = '''var hits = 0

func main() {
    val t = spawn("writer") {
        for i in range(20000) {
            hits = hits + 1
        }
        return 0
    }
    for i in range(20000) {
        hits = hits + 1
    }
    await t
    println("{hits > 0}")
}
'''


def sanitizer_works(ironc, work):
    d = os.path.join(work, '_probe')
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'probe.iron'), 'w') as f:
        f.write(PROBE)
    env = dict(os.environ, IRON_CFLAGS='-fsanitize=thread -g -O0',
               TSAN_OPTIONS='halt_on_error=0 exitcode=0')
    rc, _, _ = run([ironc, 'build', 'probe.iron', '--borrow-check=off', '-o', 'probe'], d, env=env)
    if rc != 0:
        return False
    rc, out, err = run(['./probe'], d, env=env, timeout=120)
    return 'WARNING: ThreadSanitizer: data race' in err + out


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    jobs, stride, only = 4, 1, None
    expect_open = '--expect-open' in argv
    verdicts = '--verdicts' in argv
    if '-j' in argv:
        jobs = int(argv[argv.index('-j') + 1])
    if '--stride' in argv:
        stride = int(argv[argv.index('--stride') + 1])
    if '--only' in argv:
        only = argv[argv.index('--only') + 1]
    todo = cases()
    if only:
        todo = [c for c in todo if only in '%s_%s_%s' % c]
    todo = todo[::stride]
    if '--list' in argv:
        for c in todo:
            print('%s_%s_%s' % c)
        return 0
    os.makedirs(work, exist_ok=True)
    if not sanitizer_works(ironc, work):
        print('fixed_array_turn_matrix SKIPPED: no thread-sanitized build that reports a known race here')
        return 0
    counts, bad = {}, []
    case_of = {'%s_%s_%s' % c: c for c in todo}
    with ThreadPoolExecutor(jobs) as ex:
        for name, verdict, detail in ex.map(one, [(ironc, work, c) for c in todo]):
            counts[verdict] = counts.get(verdict, 0) + 1
            if verdicts:
                print('%s %s' % (name, verdict))
            if verdict == 'rejected' and may_be_rejected(case_of[name]):
                continue
            if verdict not in ('clean', 'clean-off-only'):
                bad.append((name, verdict, detail))
    summary = ', '.join('%d %s' % (counts[k], k) for k in sorted(counts))
    if bad and not expect_open:
        for name, verdict, detail in bad[:20]:
            print('FAIL %s: %s\n%s' % (name, verdict, detail))
        print('fixed_array_turn_matrix FAILED: %d programs (%s)' % (len(todo), summary))
        return 1
    print('fixed_array_turn_matrix OK: %d programs (%s)' % (len(todo), summary))
    return 0


if __name__ == '__main__':
    sys.exit(main())
