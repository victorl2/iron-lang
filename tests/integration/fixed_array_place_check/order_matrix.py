#!/usr/bin/env python3
"""The check of a list index comes before every read it covers (#2418).

An element of an array of fixed size inside an element of a list is read
where it lies: `l[i].ps[j].n`. The check of `i` goes where that read goes,
and a later read of `l[i]` has no check of its own because this one covers
it. So the read, and whatever it is folded into, may not move past a later
one: it did, and the program read outside the list.

One program for every first read by later read by place of the code. Each
is given a list index past the end and must stop with "index out of
bounds" at the line of the first read, and one is built with an index in
range and must print what is expected. Built at -O0, where the C is run in
the order it is written, and at the default level.

  order_matrix.py IRONC WORKDIR [-j N]
"""
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''object P {
    var n: Int
    init(i: Int) { self.n = i }
}
object S {
    var ps: [P; 3]
    var ss: [String; 3]
    var ks: [P; <=4]
    var s: String
    var k: Int
    init() {
        self.ps = [P(1), P(2), P(3)]
        self.ss = ["a", "b", "c"]
        self.ks = [P(4), P(5)]
        self.s = "s"
        self.k = 6
    }
}
func at(i: Int) -> Int { return i }
func call(f: func() -> Void) { f() }
func show(late: Bool, early: String) { println("{late} {early}") }
func num(late: Bool, early: Int) { println("{late} {early}") }
func obj(late: Bool, early: P) { println("{late} {early.n}") }
func flag(late: Bool, early: Bool) { println("{late} {early}") }
'''

# (name, the first read, the function it is given to, what it prints)
EARLY = [
    ('field_of_element', 'l[i].ps[j].n', 'num', '2'),
    ('element', 'l[i].ps[j]', 'obj', '2'),
    ('string', 'l[i].ss[j]', 'show', 'b'),
    ('compared', 'l[i].ss[j] == "b"', 'flag', 'true'),
    ('bounded', 'l[i].ks[j].n', 'num', '5'),
    ('added', 'l[i].ps[j].n + l[i].ps[0].n', 'num', '3'),
]
LATE = [
    ('string', 'l[i].s == "zz"', 'false'),
    ('number', 'l[i].k == 6', 'true'),
    ('same_array', 'l[i].ps[0].n == 1', 'true'),
]
BODY = ['plain', 'closure', 'task']


def program(early, late, body, index):
    first = '    val a = %s' % early[1]
    rest = '    val b = %s\n    %s(b, a)' % (late[1], early[2])
    head = HEAD + 'func main() {\n    var l: [S] = [S(), S()]\n' \
        '    val i = at(%d)\n    val j = at(1)\n' % index
    if body == 'closure':
        head += '    call(func() {\n'
        rest += '\n    })'
    elif body == 'task':
        head += '    val t = spawn("t") {\n'
        rest += '\n    return 0\n    }\n    await t'
    return head + first + '\n' + rest + '\n}\n', head.count('\n') + 1


def run(cmd, d, env=None):
    p = subprocess.run(cmd, cwd=d, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=300)
    return p.returncode, p.stdout.decode(errors='replace')


def one(args):
    ironc, work, early, late, body, level = args
    name = '%s_then_%s_%s_%s' % (early[0], late[0], body, level or 'default')
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    env = dict(os.environ)
    if level:
        env['IRON_CFLAGS'] = '-' + level
    for index in (700000, 1):
        text, line = program(early, late, body, index)
        with open(os.path.join(d, 'p.iron'), 'w') as f:
            f.write(text)
        rc, out = run([ironc, 'build', '--borrow-check=off', 'p.iron', '-o', 'p'], d, env)
        if rc != 0:
            return name, 'does not build: ' + out[-400:]
        rc, out = run(['./p'], d)
        if index == 1:
            want = '%s %s\n' % (late[2], early[3])
            if rc != 0 or out != want:
                return name, 'prints %r (%d), not %r' % (out[-200:], rc, want)
        elif 'index out of bounds' not in out or 'p.iron:%d\n' % line not in out:
            return name, 'does not stop at line %d: %d %r' % (line, rc, out[-300:])
    return name, None


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(argv[0]), os.path.abspath(argv[1])
    jobs = int(argv[argv.index('-j') + 1]) if '-j' in argv else 4
    todo = [(ironc, work, e, l, b, o) for e in EARLY for l in LATE for b in BODY
            for o in ('O0', '')]
    bad = []
    with ThreadPoolExecutor(jobs) as ex:
        for name, why in ex.map(one, todo):
            if why:
                bad.append(name)
                print('FAIL %s: %s' % (name, why))
    if bad:
        print('fixed_array_order_matrix FAILED: %d of %d' % (len(bad), len(todo)))
        return 1
    print('fixed_array_order_matrix OK: %d programs' % len(todo))
    return 0


if __name__ == '__main__':
    sys.exit(main())
