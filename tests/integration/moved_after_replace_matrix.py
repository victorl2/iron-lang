#!/usr/bin/env python3
"""A round of a `for` loop that replaces elements and then moves the ones of
the list about: what is changed at a place afterwards is a value the loop
still reads, or the one that took the place of such a value, whichever lies
there now (#4266).

One program per kind of list. It reads scripts from its input and runs each
inside one round of a loop, through a function value, so that one build
serves every script: those that must run to the end many in one process,
under valgrind, and each that must stop in a process of its own. An operation is a letter and an index:

  s  the interface value of the element is assigned another Small
  o  the same with an Other, which owns nothing
  w  the whole element is assigned another one (kinds with objects)
  t  the object with a `drop` block that lies in the element beside the
     interface value is set to null (kinds with `t`)
  c  the interface value there is changed by a method that ends the object
     with a `drop` block it has (a Small)
  v  the list is reversed (index unused)
  r  remove(i); the element is thrown away
  i  insert(i, another element)

This script follows each program in a model. An operation that ends, where
it lies, an object that the loop has still to read must stop the program,
and so must `remove` of an element the loop has still to read. Nothing else
may stop it: each round prints what the model says, no object is read after
its `drop` block ran, and each `drop` block runs once.

Usage: moved_after_replace_matrix.py IRONC WORK [-j N] [--all] [--only KIND]
       [--expect-broken]
The scripts are all those of one and two operations, and of three with a
move between two others. --all: also every script that must stop, of which
one in STEP runs otherwise.
--expect-broken: for a compiler without the fix; fails if nothing is wrong.
"""
import argparse
import collections
import concurrent.futures
import itertools
import os
import re
import shutil
import subprocess
import sys

TYPES = '''object Res {
    var n: Int
    var label: String
    init(n: Int) {
        self.n = n
        self.label = "a label that is too long to lie in the value {n}"
    }
    drop { println("drop {self.n} {self.label.len()}") }
}
interface Shape {
    readonly func show() -> Int
    func renew()
}
object Small impl Shape {
    var tok: Res?
    init(n: Int) { self.tok = Res(n) }
    readonly func show() -> Int {
        if self.tok != null { return self.tok.n + self.tok.label.len() * 0 }
        return 0
    }
    func renew() { self.tok = null }
}
object Other impl Shape {
    var n: Int
    init(n: Int) { self.n = n }
    readonly func show() -> Int { return self.n }
    func renew() { }
}
object Row {
    var k: Int
    var s: Shape
    init(n: Int) {
        self.k = n
        self.s = Small(n)
    }
}
object Both {
    var s: Shape
    var t: Res?
    init(n: Int) {
        self.s = Small(n)
        self.t = Res(n + 1000)
    }
}
func show_of(s: Shape?) -> Int {
    if s != null { return s.show() }
    return 0
}
func renew_of(var s: Shape?) {
    if s != null { s.renew() }
}
func num_of(t: Res?) -> Int {
    if t != null { return t.n + t.label.len() * 0 }
    return 0
}
'''
COUNT = 3
ROOM = 5
STEP = 7
Kind = collections.namedtuple('Kind', 'elem shape make whole t')
ELEMS = {
    'shape': Kind('Shape', '', 'Small(%s)', False, False),
    'optional': Kind('Shape?', '', 'Small(%s)', False, False),
    'row': Kind('Row', '.s', 'Row(%s)', True, False),
    'both': Kind('Both', '.s', 'Both(%s)', True, True),
}
LISTS = {'list': '[%s]', 'bounded': '[%%s; <= %d]' % ROOM, 'array': '[%%s; %d]' % COUNT}


def program(holder, elem):
    k = ELEMS[elem]
    at = 'rows[i]' + k.shape
    bounded = holder == 'bounded'
    fill = ', '.join(k.make % n for n in range(1, COUNT + 1))
    decl = 'var rows: %s = [%s]' % (LISTS[holder] % k.elem, fill if holder == 'array' else '')
    read = {'shape': 'x.show()', 'optional': 'show_of(x)', 'row': 'x.s.show()', 'both': 'x.s.show()'}[elem]
    extra = ' {num_of(x.t)}' if k.t else ''
    ops = [('s', '%s = Small(n)' % at), ('o', '%s = Other(n)' % at),
           ('c', 'renew_of(%s)' % at if elem == 'optional' else '%s.renew()' % at),
           ('v', 'rows.reverse()')]
    if k.whole:
        ops.append(('w', 'rows[i] = ' + k.make % 'n'))
    if k.t:
        ops.append(('t', 'rows[i].t = null'))
    if bounded:
        ops += [('r', 'val gone = rows.remove(i)'), ('i', 'rows.insert(i, %s)' % k.make % 'n')]
    out = [TYPES, decl, 'var ops: [Int] = []', 'var hook: func() -> Void = func() {}',
           'func step(op: Int, i: Int, n: Int) {']
    for c, text in ops:
        out.append('    if op == %d { %s }' % (ord(c), text))
    empty = [] if holder == 'array' else ['    rows.clear()']
    full = (['    rows = [%s]' % fill] if holder == 'array' else
            ['    rows.push(%s)' % k.make % n for n in range(1, COUNT + 1)])
    # (an array has its first values when the program starts, and those of a
    # script that ran are ended by the next one)
    out += ['}', 'func script() {', '    for p in range(ops.len() / 2) {',
            '        step(ops[p * 2], ops[p * 2 + 1], 11 + p)', '    }', '}',
            'func walk(at: Int) {', '    var i = 0', '    for x in rows {',
            '        if i == at { hook() }',
            '        println("read {%s}%s")' % (read, extra), '        i = i + 1', '    }', '}',
            'func number() -> Int {', '    val line = IO.read_line()',
            '    if line == null { return -1 }', '    return line.to_int_or(-1)', '}',
            'func main() {', '    hook = script', '    while true {', '        val at = number()',
            '        if at < 0 { break }', '        ops.clear()', '        for p in range(number()) { ops.push(number()) }']
    out += ['    ' + ln for ln in full]
    out += ['        println("begin")', '        walk(at)', '        println("end")']
    out += ['    ' + ln for ln in empty]
    out += ['    }', '}', '']
    return 'import io\n' + '\n'.join(out)


class Value:
    """An interface value or an object beside one: its number, and whether
    an object with a `drop` block is in it."""
    def __init__(self, n, owns=True):
        self.n, self.owns = n, owns


def element(elem, n):
    return {'s': Value(n), 't': Value(n + 1000)} if elem == 'both' else {'s': Value(n)}


def model(holder, elem, at, script):
    """What each round reads; `stops` when the program must stop. None for
    a script with an index the list does not have, or that an open issue holds."""
    rows = [element(elem, n) for n in range(1, COUNT + 1)]
    copied = holder != 'list'
    first = [dict(e) for e in rows]
    lines = []
    for i in range(COUNT):
        mine = first[i] if copied else dict(rows[i])
        if i == at:
            reads = [v for e in (first[i:] if copied else [mine]) for v in e.values()]
            own = rows[i:] if copied else [rows[i]]
            for p, (op, j) in enumerate(script):
                n = 11 + p
                if op != 'v' and (j >= len(rows) + (op == 'i') or op == 'i' and len(rows) == ROOM):
                    return None
                if op == 'v':
                    rows.reverse()
                elif op == 'i':
                    rows.insert(j, element(elem, n))
                elif op == 'r':
                    if any(v in reads for v in rows[j].values()):
                        return 'stops'
                    # (#2599: such an element may not leave the list, although
                    # its objects with a `drop` block were all replaced)
                    if elem == 'row' and any(rows[j] is e for e in own):
                        return None
                    del rows[j]
                elif op in 'so':
                    # (a value the loop reads is kept for it)
                    rows[j]['s'] = Value(n, op == 's')
                elif op == 'w':
                    if 't' in rows[j] and rows[j]['t'].owns and rows[j]['t'] in reads:
                        return 'stops'
                    rows[j] = element(elem, n)
                else:
                    v = rows[j]['t' if op == 't' else 's']
                    if v.owns and v in reads:
                        return 'stops'
                    if v.owns:
                        v.owns = False
                        v.n = 0
        lines.append('read ' + ' '.join(str(v.n) for v in mine.values()))
        if len(rows) <= i + 1 and not copied:
            break
    return lines + ['end']


def letters(holder, elem):
    k = ELEMS[elem]
    change = ['s', 'o', 'c'] + ['w'] * k.whole + ['t'] * k.t
    move = ['v'] + ['r', 'i'] * (holder == 'bounded')
    return change, move


def scripts(holder, elem):
    change, move = letters(holder, elem)
    does = [(c, j) for c in change for j in range(COUNT)]
    moves = [(m, j) for m in move for j in ((0,) if m == 'v' else range(COUNT + 1) if m == 'i' else range(COUNT))]
    both = does + moves
    yield from ((a,) for a in both)
    yield from itertools.product(both, both)
    yield from itertools.product(does, moves, does)


def judge(want, lines):
    """What is wrong with the lines one script printed, or None."""
    drops = [int(ln.split()[1]) for ln in lines if ln.startswith('drop')]
    if len(drops) != len(set(drops)):
        return 'a drop block ran twice'
    gone = set()
    for ln in lines:
        nums = [int(n) for n in re.findall(r'\d+', ln)]
        if ln.startswith('drop'):
            gone.add(nums[0])
        elif gone & set(nums):
            return 'read after its drop block ran: ' + ln
    if want != 'stops' and [ln for ln in lines if not ln.startswith('drop')] != want:
        return 'want %s' % want
    return None


def run(exe, cases, valgrind):
    text = ''.join('%d\n%d\n' % (at, 2 * len(script)) + ''.join('%d\n%d\n' % (ord(c), j) for c, j in script)
                   for at, script in cases)
    cmd = (['valgrind', '-q', '--error-exitcode=99', '--leak-check=full'] if valgrind else []) + [exe]
    return subprocess.run(cmd, input=text, capture_output=True, text=True, timeout=300)


def batch(job):
    """[(script, what is wrong)] of scripts that run in one process."""
    exe, name, want, cases, valgrind = job
    ran = run(exe, cases, valgrind)
    parts = [p.split('\n')[:-1] for p in ran.stdout.split('begin\n')]
    first, parts = parts[0], parts[1:]
    wrong = []
    if want[0] == 'stops':
        why = judge('stops', parts[0] if parts else [])
        if not why and not (ran.returncode not in (0, 99) and 'iron: ' in ran.stderr):
            why = 'must stop, exit %d' % ran.returncode
        return [(title(name, *cases[0]), why, ran.stdout)] if why else []
    for k, case in enumerate(cases):
        # (the values an array had before, from the script before this one,
        # end before "begin" and are left out)
        lines = parts[k] if k < len(parts) else []
        cut = lines.index('end') + 1 if 'end' in lines and '_array_' in '_' + name else len(lines)
        why = judge(want[k], lines[:cut])
        if why:
            wrong.append((title(name, *case), why, '\n'.join(lines) + ran.stderr[:200]))
            if len(parts) <= k + 1 and len(cases) > k + 1:      # it stopped: the others have not run
                return wrong + batch((exe, name, want[k + 1:], cases[k + 1:], valgrind))
    if not wrong and ran.returncode:
        wrong.append((name, 'exit %d: %s' % (ran.returncode, ran.stderr[:900]), ''))
    return wrong


def title(name, at, script):
    return '%s round %d: %s' % (name, at, ' '.join('%s%d' % op for op in script))


def build(job):
    ironc, work, holder, elem = job
    name = '%s_%s' % (holder, elem)
    source, exe = os.path.join(work, name + '.iron'), os.path.join(work, name + ('.exe' if os.name == 'nt' else ''))
    with open(source, 'w') as f:
        f.write(program(holder, elem))
    ran = subprocess.run([ironc, 'build', '--borrow-check=off', source, '-o', exe], cwd=work,
                         capture_output=True, text=True)
    return name, exe, '' if ran.returncode == 0 and os.path.exists(exe) else (ran.stdout + ran.stderr)[:1500]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ironc')
    ap.add_argument('work')
    ap.add_argument('-j', type=int, default=int(os.environ.get('IRON_TEST_JOBS', '2')))
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--only', default='')
    ap.add_argument('--expect-broken', action='store_true')
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    memcheck = shutil.which('valgrind') is not None
    kinds = [(h, e) for h in LISTS for e in ELEMS if a.only in '%s_%s' % (h, e)]
    with concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        built = list(pool.map(build, [(os.path.abspath(a.ironc), work, h, e) for h, e in kinds]))
        for name, _, wrong in built:
            if wrong:
                print('FAIL %s does not build: %s' % (name, wrong))
        if not built or any(w for _, _, w in built):
            return 1
        jobs, runs, stops = [], 0, 0
        for (h, e), (name, exe, _) in zip(kinds, built):
            good = []
            for n, s in enumerate(scripts(h, e)):
                for at in (0, 1):
                    want = model(h, e, at, s)
                    if want == 'stops':
                        if a.all or len(s) < 2 or (n + at) % STEP == 0:
                            stops += 1
                            jobs.append((exe, name, [want], [(at, s)], False))
                    elif want:
                        good.append((want, (at, s)))
            runs += len(good)
            for n in range(0, len(good), 100):
                part = good[n:n + 100]
                jobs.append((exe, name, [w for w, _ in part], [c for _, c in part], memcheck))
        wrong = [w for r in pool.map(batch, jobs) for w in r]
    for name, why, text in wrong[:40]:
        print('FAIL %s: %s\n    %s' % (name, why, ' | '.join(text.split('\n'))))
    groups = collections.Counter((n.split()[0], w.split(':')[0].split(',')[0]) for n, w, _ in wrong)
    for key, count in sorted(groups.items()):
        print('%6d  %s: %s' % (count, *key))
    print('%d scripts run, %d stop, %d wrong%s' % (runs, stops, len(wrong), '' if memcheck else ' (without valgrind)'))
    if a.expect_broken:
        return 0 if wrong else 1
    if not wrong:
        shutil.rmtree(work, ignore_errors=True)
    return 1 if wrong else 0


if __name__ == '__main__':
    sys.exit(main())
