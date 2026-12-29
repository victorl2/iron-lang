#!/usr/bin/env python3
"""The result of a call that an element of a list was lent to (#2754).

The address of an element of a growable list is lent to one call (manual
6.4): the pointer lives for that call, and what the callee keeps of it is
stale once the call has returned. A callee that hands the pointer back, by
itself or inside the value it returns, and a caller that uses that result
where it is written, uses a stale pointer:

    use(mk(xs[0]).p)        # func mk(p: *Holder) -> Keep { return Keep(p) }

Before #2754 the checker reported only `f(g(xs[0]))` with `g` returning the
pointer itself, and only in a function with a binding; and a build without the checker
that inlined the small callee lost the pin and the generation of the call,
so the pointer was read after the list had moved (invalid reads).

This writes one program for every combination that makes sense of

  carrier  how the callee hands the pointer back: the pointer, an object
           with it, an object in an object, a list, a generic box, the
           receiver's own address (`xs[0].me()`)
  size     the callee is small enough to be inlined, or is not
  place    the list: a global read in a function with no binding of its
           own, a global beside a binding, a local, a field of a global
           object, a list in a list
  use      what is done with the result where it is written: given to a
           function that only reads, given to a function that grows the
           list first, a field read, an interpolation, a condition,
           returned, an element of a list literal, the whole value given
           to a function

and requires of each

  check                       accepted (the rule is the checker's)
  check --borrow-check=on     E0376
  check --borrow-check=strict E0376
  unchecked build, run          stops (a stale pointer, or the list changed
                              under a pointer in use) with no invalid read
                              under valgrind

and of the near misses (the callee returns a number, a copy, a pointer to
something else, a value whose pointer is not read; the result is a
statement): accepted in the three modes, a clean run with the output
expected.

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts]

--stride N takes every Nth program of the matrix (the suite runs one in
seven); the near misses always run. --expect-open is for a compiler from
before #2754: a program that is accepted or goes on where it must not is
counted and is no failure. --verdicts prints the verdict of every program.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

STALE = 'stale pointer dereference'
PIN = 'list changed while a pointer to one of its elements is in use'

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }

object Holder {
    var note: String
    var n: Int
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
    }
    func me() -> *Holder { %(pad)sreturn self }
}

object Keep { val p: *Holder }
object Outer { val k: Keep }
object GBox[T] { val v: T }
object KeepN {
    val p: *Holder
    val n: Int
}
object Shelf {
    var items: [Holder]
    init() { self.items = [Holder(1), Holder(2)] }
}

var xs: [Holder] = [Holder(1), Holder(2)]
var xss: [[Holder]] = [[Holder(1), Holder(2)], [Holder(3)]]
var g: Shelf = Shelf()
var base: Holder = Holder(7)

func pad(n0: Int) -> Int {
    var n = n0
    for i in range(3) { n += i }
    if n > 100 { println("big") }
    return n
}

func grow() {
    for i in range(40) {
        xs.push(Holder(i))
        xss[0].push(Holder(i))
        g.items.push(Holder(i))
    }
}

func first(p: *Holder) -> *Holder { %(pad)sreturn p }
func mk(p: *Holder) -> Keep { %(pad)sreturn Keep(p) }
func mko(p: *Holder) -> Outer { %(pad)sreturn Outer(Keep(p)) }
func mkl(p: *Holder) -> [*Holder] { %(pad)sreturn [p] }
func mkg(p: *Holder) -> GBox[*Holder] { %(pad)sreturn GBox[*Holder](p) }

func cnt(p: *Holder) -> Int { return p.n }
func cp(p: *Holder) -> Holder { return Holder(p.n) }
func other(p: *Holder) -> *Holder { %(pad)sreturn base }
func mkbase(p: *Holder) -> Keep { %(pad)sreturn Keep(base) }
func mkn(p: *Holder) -> KeepN { %(pad)sreturn KeepN(p, 5) }

func quiet(p: *Holder) { println(p.note.upper()) }
func use(p: *Holder) {
    grow()
    println(p.note.upper())
}
func quietk(k: Keep) { println(k.p.note.upper()) }
func quieto(o: Outer) { println(o.k.p.note.upper()) }
func quietl(l: [*Holder]) { println(l[0].note.upper()) }
func quietg(b: GBox[*Holder]) { println(b.v.note.upper()) }
func quietv(h: Holder) { println(h.note.upper()) }
'''

# carrier: (the call, given the element; the pointer in its result; the
# function that takes the whole result)
CARRIERS = {
    'pointer': ('first(%s)', '%s', 'quiet'),
    'object': ('mk(%s)', '%s.p', 'quietk'),
    'nested': ('mko(%s)', '%s.k.p', 'quieto'),
    'list': ('mkl(%s)', '%s[0]', 'quietl'),
    'box': ('mkg(%s)', '%s.v', 'quietg'),
    'self': ('%s.me()', '%s', 'quiet'),
}
SIZES = ('small', 'large')
# place: (the element, a line before the use, the function has a binding)
PLACES = {
    'global_alone': ('xs[0]', ''),
    'global': ('xs[0]', '    val z = 3\n    println("{z}")\n'),
    'local': ('ls[0]', '    var ls: [Holder] = [Holder(1), Holder(2)]\n    ls.push(Holder(3))\n'),
    'field': ('g.items[0]', ''),
    'inner': ('xss[0][1]', ''),
}
USES = ('reader', 'grower', 'field', 'interp', 'cond', 'returned', 'literal', 'whole')


def program(carrier, size, place, use):
    call, part, whole = CARRIERS[carrier]
    elem, before = PLACES[place]
    result = call % elem
    ptr = part % result
    head = HEAD % {'pad': 'pad(1)\n    ' if size == 'large' else ''}
    if use == 'returned':
        if place == 'local':
            return None     # the list would end with the function as well
        return head + ('\nfunc ret() -> *Holder {\n%s    return %s\n}\n\n'
                       'func main() {\n    quiet(ret())\n}\n' % (before, ptr))
    if use == 'grower' and place == 'local':
        return None         # nothing but the function reaches the list
    line = {
        'reader': 'quiet(%s)' % ptr,
        'grower': 'use(%s)' % ptr,
        'field': 'println(%s.note.upper())' % ptr,
        'interp': 'println("{%s.n}")' % ptr,
        'cond': 'if %s.n > 0 { println("positive") }' % ptr,
        'literal': 'quietl([%s])' % ptr,
        'whole': '%s(%s)' % (whole, result),
    }[use]
    return head + '\nfunc main() {\n%s    %s\n}\n' % (before, line)


def matrix():
    out = []
    for carrier in CARRIERS:
        for size in SIZES:
            for place in PLACES:
                for use in USES:
                    src = program(carrier, size, place, use)
                    if src is not None:
                        out.append(('%s-%s-%s-%s' % (carrier, size, place, use), src, None))
    return out


def near_misses():
    out = []
    n7 = 'NAME NUMBER 17 LONG ENOUGH FOR THE HEAP\n'
    n11 = 'NAME NUMBER 11 LONG ENOUGH FOR THE HEAP\n'
    for size in SIZES:
        head = HEAD % {'pad': 'pad(1)\n    ' if size == 'large' else ''}
        cases = {
            'number': ('println("{cnt(xs[0])}")', '1\n'),
            'copy': ('quietv(cp(xs[0]))', n11),
            'other_pointer': ('quiet(other(xs[0]))', n7),
            'other_in_object': ('quietk(mkbase(xs[0]))', n7),
            'plain_part': ('println("{mkn(xs[0]).n}")', '5\n'),
            'bound_plain_part': ('val k = mkn(xs[0])\n    println("{k.n}")', '5\n'),
            'statement': ('mk(xs[0])\n    first(xs[0])\n    println("done")', 'done\n'),
            'bound_unused': ('val k = mk(xs[0])\n    println("done")', 'done\n'),
            'element_itself': ('quiet(xs[0])', n11),
        }
        for name, (body, expect) in cases.items():
            out.append(('near-%s-%s' % (name, size),
                        head + '\nfunc main() {\n    %s\n}\n' % body, expect))
    return out


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def one(args):
    ironc, work, name, src, expect, valgrind = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, 'p.iron')
    with open(path, 'w') as f:
        f.write(src)
    problems = []
    opens = []
    codes = []
    for mode in ('--borrow-check=off', '--borrow-check=on', '--borrow-check=strict'):
        rc, o, e = run([ironc, 'check'] + ([mode] if mode else []) + ['p.iron'], d)
        found = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        codes.append('%s' % (','.join(found) or 'ok'))
        label = mode or 'check'
        if rc == -99:
            problems.append('%s: timeout' % label)
        elif expect is None and mode != '--borrow-check=off':
            if 'E0376' not in found:
                opens.append('%s: no E0376 (%s)' % (label, ','.join(found) or 'accepted'))
        elif rc != 0:
            problems.append('%s: rejected (%s)' % (label, ','.join(found)))
    rc, o, e = run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], d)
    if rc != 0:
        problems.append('build failed: %s' % (o + e).strip()[-300:])
        return name, problems, opens, codes + ['no-build']
    cmd = ['./p']
    if valgrind:
        cmd = [valgrind, '-q', '--error-exitcode=9'] + cmd
    rc, o, e = run(cmd, d)
    invalid = 'Invalid read' in e or 'Invalid write' in e
    stopped = STALE in e or PIN in e
    if expect is None:
        verdict = 'invalid-read' if invalid else 'stopped' if stopped else 'went-on rc=%d' % rc
        if invalid or not stopped:
            opens.append('run: %s' % verdict)
    else:
        verdict = 'clean' if rc == 0 and o == expect and not invalid else 'rc=%d' % rc
        if verdict != 'clean':
            problems.append('run: rc=%d out=%r err=%r' % (rc, o[-200:], e[-300:]))
    return name, problems, opens, codes + [verdict]


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    jobs, stride, only = 4, 1, None
    listing = expect_open = verdicts = False
    i = 2
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--only':
            only = argv[i + 1]; i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-open':
            expect_open = True
        elif a == '--verdicts':
            verdicts = True
        else:
            print('unknown argument %s' % a)
            return 2
        i += 1
    cells = matrix()
    progs = cells[::stride] + near_misses()
    if only:
        progs = [p for p in progs if only in p[0]]
    if listing:
        for name, _, _ in progs:
            print(name)
        print('%d programs (%d in the whole matrix)' % (len(progs), len(cells)))
        return 0
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('lent_result_matrix SKIPPED (no valgrind)')
        return 0
    os.makedirs(work, exist_ok=True)
    failed = opened = 0
    with ThreadPoolExecutor(jobs) as ex:
        for name, problems, opens, codes in ex.map(
                one, [(ironc, work, n, s, e, valgrind) for n, s, e in progs]):
            if verdicts:
                print('%s: %s' % (name, ' '.join(codes)))
            if opens and expect_open:
                opened += 1
            else:
                problems = problems + opens
            if problems:
                failed += 1
                print('FAIL %s: %s' % (name, '; '.join(problems)))
    if failed:
        print('lent_result_matrix FAILED: %d of %d programs' % (failed, len(progs)))
        return 1
    if expect_open:
        print('%d of %d programs open' % (opened, len(progs)))
    print('lent_result_matrix OK (%d programs)' % len(progs))
    return 0


if __name__ == '__main__':
    sys.exit(main())
