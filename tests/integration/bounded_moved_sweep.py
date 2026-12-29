#!/usr/bin/env python3
"""Elements of a bounded vector moved or handed out under a reader (#2045).

A reader holds element `r` of a bounded vector of three elements while a
function value runs one or two operations on the vector: `remove(k)`,
`insert(k, x)`, `pop()`, `push(x)`, the assignment of element `k`, `clear()`.
The readers are the ones generated code holds by the address of the element:

  lent   an interface value given by value to a function that runs the change
  match  the subject of a match on an enum, read in the arm
  for    a `for` loop over the vector that reads one element in an arm.
         The loop over a vector of enums reads a copy of the vector that
         owns what it copied (#2136), so nothing is held in the vector and
         no operation stops it (`for`). The loop over a vector of interface
         values holds the place of every element it has still to read,
         the one in the arm and the ones behind it (`for_iface`, #2136)
  view   an arm of a type match on a `var` parameter given the element.
         The parameter is the address of the element's slot, so the call
         also pins the element (#2483): an operation that leaves the
         vector with no element at that index stops the program (`an
         element left its bounded vector while a call that uses it is
         running`), and one that gives the slot to another element does
         too (`remove(k)` before it, `insert(k, x)` at or before it: `an
         element moved in its bounded vector ...`, #3000). After such a
         change an assignment through the parameter released the value of
         the element that had taken the slot.

A model follows where the element goes. `remove` and `insert` shift it, and
the reader goes on reading the value it had; the assignment of the element
and `clear()` release it, which parks it for the reader; `remove` and `pop`
of the element itself, while the reader still holds it, stop the program
(`remove() of an element that is in use`), and for the loop over interface
values so do `remove` and `pop` of an element the loop has not reached yet.
Every sequence that does not stop
is one scenario of one program per reader, whose output the model predicts
(what the reader read, then the vector); a sample of the sequences that stop
is one program each. All of it runs under valgrind: no memory error, no
leak, the predicted output or the stop.

Usage: bounded_moved_sweep.py IRONC WORK_DIR [--stops N]
"""
import itertools
import os
import shutil
import subprocess
import sys

CAP = 5
START = [1, 2, 3]

ENUM = '''enum Bag {
    Items([Int]),
    None
}
func weight(b: Bag) -> Int {
    match b {
        Bag.Items(xs) -> { return xs.sum() }
        Bag.None -> { return 0 }
    }
}
'''
IFACE = '''interface Shape {
    readonly func area() -> Int
}
object Circle impl Shape {
    val r: Int
    val marks: [Int]
    readonly func area() -> Int { return self.marks.sum() }
}
object Square impl Shape {
    val s: Int
    val t: Int
    val u: Int
    readonly func area() -> Int { return self.s }
}
'''
# kind -> (declarations, element type, an element that owns memory, one that
# does not, how to print an element)
KINDS = {
    'enum': (ENUM, 'Bag', 'Bag.Items([{0}, {0}])', 'Bag.None', 'weight(bv[i])'),
    'iface': (IFACE, 'Shape', 'Circle({0}, [{0}, {0}])', 'Square(0, 4096, 4096)', 'bv[i].area()'),
}
READERS = {
    'lent': ('iface', '''func read(a: Shape, f: func() -> Void) {
    match a {
        Circle(c) -> {
            f()
            println("read {c.marks.sum()} {c.r}")
        }
        Square(q) -> println("read square")
    }
}
''', 'read(bv[{r}], {f})'),
    'match': ('enum', '''func read(i: Int, f: func() -> Void) {
    match bv[i] {
        Bag.Items(xs) -> {
            f()
            println("read {xs.sum()} {xs[0]}")
        }
        Bag.None -> println("read none")
    }
}
''', 'read({r}, {f})'),
    'for': ('enum', '''func read(at: Int, f: func() -> Void) {
    var i = 0
    for b in bv {
        if i == at {
            match b {
                Bag.Items(xs) -> {
                    f()
                    println("read {xs.sum()} {xs[0]}")
                }
                Bag.None -> println("read none")
            }
            break
        }
        i += 1
    }
}
''', 'read({r}, {f})'),
    'for_iface': ('iface', '''func read(at: Int, f: func() -> Void) {
    var i = 0
    for s in bv {
        if i == at {
            match s {
                Circle(c) -> {
                    f()
                    println("read {c.marks.sum()} {c.r}")
                }
                Square(q) -> println("read square")
            }
            break
        }
        i += 1
    }
}
''', 'read({r}, {f})'),
    'view': ('iface', '''func read(var a: Shape, f: func() -> Void) {
    match a {
        Circle(c) -> {
            f()
            println("read {c.marks.sum()} {c.r}")
        }
        Square(q) -> println("read square")
    }
}
''', 'read(bv[{r}], {f})'),
}

OPS = ([('remove', k) for k in range(4)] + [('insert', k) for k in range(5)] +
       [('pop',), ('push',), ('clear',)] + [('assign', k) for k in range(4)])


def apply(vec, held, op, fresh):
    """The vector after `op`, or None when the operation is out of range.
    `held` are the ids the reader still holds in the vector.
    Returns (vec, held, stops)."""
    vec = list(vec)
    held = set(held)
    name = op[0]
    if name == 'remove':
        if op[1] >= len(vec):
            return None
        gone = vec.pop(op[1])
        return vec, held, gone in held
    if name == 'pop':
        if not vec:
            return None
        gone = vec.pop()
        return vec, held, gone in held
    if name == 'insert':
        if op[1] > len(vec) or len(vec) >= CAP:
            return None
        vec.insert(op[1], fresh)
        return vec, held, False
    if name == 'push':
        if len(vec) >= CAP:
            return None
        vec.append(fresh)
        return vec, held, False
    if name == 'clear':
        return [], set(), False
    if op[1] >= len(vec):
        return None
    held.discard(vec[op[1]])
    vec[op[1]] = 0
    return vec, held, False


def op_text(kind, op, fresh):
    owns, plain = KINDS[kind][2], KINDS[kind][3]
    name = op[0]
    if name == 'remove':
        return f'bv.remove({op[1]})'
    if name == 'pop':
        return 'bv.pop()'
    if name == 'insert':
        return f'bv.insert({op[1]}, {owns.format(fresh)})'
    if name == 'push':
        return f'bv.push({owns.format(fresh)})'
    if name == 'clear':
        return 'bv.clear()'
    return f'bv[{op[1]}] = {plain}'


# The readers that read a copy of their own: nothing they hold is in the
# vector, and no operation on it stops them.
OWNED = ('for',)
# The readers that hold every element from theirs on: a loop that has
# still to read them.
REST = ('for_iface',)
# The readers that are given the address of the element's slot: the vector
# has to keep an element at that index (#2483), and the same one (#3000).
SLOT = ('view',)
SLOT_MESSAGE = {
    'left': 'iron: an element left its bounded vector while a call that uses it is running',
    'moved': 'iron: an element moved in its bounded vector while a call that uses it is running',
}


def scenarios(owned=False, rest=False, slot=False):
    """(r, ops, final vector or None when the sequence stops, stopping op index,
    the stop of the slot: 'left' without its element, 'moved' when it is in
    another one, None for a stop of the hold)."""
    out = []
    for n in (1, 2):
        for ops in itertools.product(OPS, repeat=n):
            for r in range(len(START)):
                vec, held, ok, stop = list(START), set(START[r:] if rest else [START[r]]), True, None
                left = None
                for i, op in enumerate(ops):
                    res = apply(vec, held, op, 7 + i)
                    if res is None:
                        ok = False
                        break
                    vec, held, stops = res
                    if stops and not owned:
                        stop = i
                        break
                    if slot and (op[0] == 'remove' and op[1] < r or op[0] == 'insert' and op[1] <= r):
                        stop, left = i, 'moved'
                        break
                    if slot and (len(vec) <= r or op == ('remove', r)):
                        stop, left = i, 'left'
                        break
                if ok:
                    out.append((r, ops, None if stop is not None else vec, stop, left))
    return out


def program(reader, cases):
    kind, read_fn, call = READERS[reader]
    decls, elem_t, owns, _, show = KINDS[kind]
    src = [decls, f'var bv: [{elem_t}; <={CAP}] = []\n', read_fn]
    src.append('func refill() {\n    bv.clear()\n' +
               ''.join(f'    bv.push({owns.format(v)})\n' for v in START) + '}\n')
    src.append('func show() {\n    var line = "now"\n    for i in range(bv.len()) { line = "{line} {' +
               show + '}" }\n    println(line)\n}\n')
    main, expected = [], []
    for n, (r, ops, vec, stop, _) in enumerate(cases):
        body = ''.join(f'    {op_text(kind, op, 7 + i)}\n' for i, op in enumerate(ops))
        if stop is not None:
            body = 'println("before")\n'.join(
                [''.join(f'    {op_text(kind, op, 7 + i)}\n' for i, op in enumerate(ops[:stop])) + '    ',
                 f'    {op_text(kind, ops[stop], 7 + stop)}\n    println("after")\n'])
        src.append(f'func change{n}() {{\n{body}}}\n')
        main.append(f'    refill()\n    {call.format(r=r, f=f"change{n}")}\n    show()\n')
        if stop is None:
            v = START[r]
            expected.append(f'read {2 * v} {v}')
            expected.append('now' + ''.join(f' {2 * x}' for x in vec))
    src.append('func main() {\n' + ''.join(main) + '}\n')
    return ''.join(src), '\n'.join(expected) + ('\n' if expected else '')


def run(ironc, work, name, src, leaks=True):
    path = os.path.join(work, name + '.iron')
    with open(path, 'w') as f:
        f.write(src)
    exe = os.path.join(work, name + '.bin')
    b = subprocess.run([ironc, 'build', '--borrow-check=off', path, '-o', exe], cwd=work, capture_output=True, text=True,
                       timeout=600)
    if b.returncode != 0 or not os.path.exists(exe):
        return None, 'does not build:\n' + b.stdout + b.stderr
    # A program that stops leaves what it held: only its accesses count.
    check = ['--leak-check=full', '--errors-for-leak-kinds=definite,indirect'] if leaks else \
            ['--leak-check=no']
    v = subprocess.run(['valgrind', '-q', '--error-exitcode=77'] + check + [exe],
                       capture_output=True, text=True, timeout=1800,
                       preexec_fn=lambda: __import__('resource').setrlimit(
                           __import__('resource').RLIMIT_CORE, (0, 0)))
    return v, None


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    stops_wanted = int(sys.argv[sys.argv.index('--stops') + 1]) if '--stops' in sys.argv else 6
    if not shutil.which('valgrind'):
        print('bounded_moved_sweep SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    failed = 0
    ran = stopped = 0
    for reader in READERS:
        cases = scenarios(reader in OWNED, reader in REST, reader in SLOT)
        runs = [c for c in cases if c[3] is None]
        stops = [c for c in cases if c[3] is not None]
        src, expected = program(reader, runs)
        v, err = run(ironc, work, f'runs_{reader}', src)
        if err or v.returncode != 0 or v.stderr.strip() or v.stdout != expected:
            failed += 1
            print(f'FAIL: runs_{reader}: ' + (err or f'exit {v.returncode}\n{v.stderr[:3000]}'))
            if not err and v.stdout != expected:
                got, want = v.stdout.split('\n'), expected.split('\n')
                for i, (a, b) in enumerate(zip(got, want)):
                    if a != b:
                        r, ops, vec, _, _ = runs[i // 2]
                        print(f'  scenario {i // 2}: reader at {r}, {ops}: got `{a}`, expected `{b}`')
                        break
        else:
            ran += len(runs)
        # A sample of the sequences that stop, spread over the list, of
        # each kind of stop.
        sample = []
        for kind in (None, 'left', 'moved'):
            of_kind = [c for c in stops if c[4] == kind]
            step = max(1, len(of_kind) // stops_wanted)
            sample += of_kind[::step][:stops_wanted]
        for n, case in enumerate(sample):
            src, _ = program(reader, [case])
            v, err = run(ironc, work, f'stops_{reader}_{n}', src, leaks=False)
            op = case[1][case[3]][0]
            message = SLOT_MESSAGE[case[4]] if case[4] else f'iron: {op}() of an element that is in use'
            ok = (not err and v.returncode in (134, -6) and message in v.stderr and
                  '==' not in v.stderr and v.stdout.rstrip('\n').split('\n')[-1] == 'before')
            if not ok:
                failed += 1
                print(f'FAIL: stops_{reader}_{n}: reader at {case[0]}, {case[1]}: ' +
                      (err or f'exit {v.returncode}\n{v.stdout[-300:]}\n{v.stderr[:3000]}'))
            else:
                stopped += 1
    if failed:
        print(f'bounded_moved_sweep: {failed} failure(s)')
        return 1
    left = len([c for c in scenarios(slot=True) if c[4]])
    print(f'bounded_moved_sweep OK ({ran} scenarios ran as the model predicts over {len(READERS)} readers, '
          f'{len(scenarios()) - len([c for c in scenarios() if c[3] is None])} sequences stop for '
          f'a reader that holds its element in the vector, {left} more for a reader that is given the '
          f'address of its slot, and {stopped} runs of them were made)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
