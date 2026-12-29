#!/usr/bin/env python3
"""One place given for two names of a function is E0377 on every build (#3001).

A function takes a view of a part of one parameter, changes that part
through another and reads the view. Alone it is right. A call that gives
one place for both is not, and `run(c, c)` is E0328 on every build; the
same with a place that is no plain name (`run(cs[0], cs[0])`) was E0377
with the checker alone, and an unchecked build read freed memory.

This writes one program for every

  body    what the function holds and how the change ends it
  call    how the caller writes the one place twice
  near    two places that are not one, or a function that does no harm

and requires

  - one place twice: E0377 (E0328 for a plain name) in the three modes,
    and built with --no-borrow-check an invalid read under valgrind, or
    the stop at the pin of the view before one;
  - a near miss: accepted by an unchecked check, and that build runs to
    its end under valgrind with no memory error.

  matrix.py IRONC WORKDIR [-j N] [--stride N] [--only SUBSTRING] [--expect-open]

--expect-open is for a compiler from before the rule: a program a plain
check accepts is counted, and must fail in an unchecked build.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    init(i: Int) { self.note = name(i + 10) }
}
object Crate {
    var hs: [Holder]
    var t: String
    init() {
        self.hs = [Holder(1), Holder(2)]
        self.t = name(5)
    }
    func more() -> Int {
        for i in range(40) { self.hs.push(Holder(i)) }
        return 1
    }
    func with(var b: Crate) {
        val a = 0
@SELF@
    }
}
object Desk {
    var c: Crate
    var d: Crate
    init() {
        self.c = Crate()
        self.d = Crate()
    }
@DESK@
}
func two(v: View[Holder], n: Int) { println(v[1].note.upper()) }
func run(var a: Crate, var b: Crate) {
@BODY@
}
@MORE@
func main() {
    var cs: [Crate] = [Crate(), Crate(), Crate()]
    var w = Desk()
    val i = 1
    println("{cs.len()} {w.c.hs.len()} {i}")
    @CALL@
    println("end")
}
'''

# What the function does: the view of `a`, the change of `b`, the read.
BODIES = {
    'grow': 'val v = a.hs.view()\nb.more()\nprintln(v[1].note.upper())',
    'push': 'val v = a.hs.view()\nfor k in range(40) { b.hs.push(Holder(k)) }\n'
            'println(v[1].note.upper())',
    'slice': 'val v = a.hs.view().slice(1, 2)\nb.more()\nprintln(v[0].note.upper())',
    'mut': 'var v = a.hs.view_mut()\nb.more()\nv[1].note = name(3)',
    'replace': 'val v = a.hs.view()\nb = Crate()\nprintln(v[1].note.upper())',
    'relist': 'val v = a.hs.view()\nb.hs = [Holder(7)]\nprintln(v[1].note.upper())',
    'text': 'val v = a.t.bytes()\nb.t = name(77)\nprintln(v.to_string())',
    'inner': 'val v = a.hs[0].note.bytes()\nb.hs[0].note = name(77)\nprintln(v.to_string())',
    'clear': 'val v = a.hs[0].note.bytes()\nb.hs.clear()\nprintln(v.to_string())',
    'given': 'val v = a.hs.view()\ntwo(v, b.more())',
}

# (statement of main, more functions, more methods of Desk)
CALLS = {
    'name': ('var c = Crate()\n    run(c, c)', '', ''),
    'element': ('run(cs[0], cs[0])', '', ''),
    'elementval': ('run(cs[i], cs[i])', '', ''),
    'elementvar': ('var j = 0\n    j += 1\n    run(cs[j], cs[j])', '', ''),
    'elementsum': ('run(cs[i + 1], cs[i + 1])', '', ''),
    'elementlast': ('run(cs[cs.len() - 1], cs[cs.len() - 1])', '', ''),
    'field': ('run(w.c, w.c)', '', ''),
    'receiver': ('w.c.with(w.c)', '', ''),
    'receiverelement': ('cs[0].with(cs[0])', '', ''),
    'receivername': ('var c = Crate()\n    c.with(c)', '', ''),
    'self': ('w.go()', '', '    func go() { run(self.c, self.c) }'),
    'selfreceiver': ('w.go()', '', '    func go() { self.c.with(self.c) }'),
    'param': ('go(w)', 'func go(var q: Desk) { run(q.c, q.c) }', ''),
    'middle': ('mid(cs[0], cs[0])', 'func mid(var x: Crate, var y: Crate) { run(x, y) }', ''),
    'middlefield': ('mid(w, w.c)', 'func mid(var x: Desk, var y: Crate) { run(x.c, y) }', ''),
    'handle': ('val s: shared Desk = shared Desk()\n    run(s.c, s.c)', '', ''),
    'deep': ('var ds: [Desk] = [Desk()]\n    run(ds[0].c, ds[0].c)', '', ''),
    'third': ('three(cs[0], cs[1], cs[0])',
              'func three(var a: Crate, var o: Crate, var b: Crate) {\n    o.more()\n@BODY@\n}', ''),
    'thirdlate': ('three(cs[0], cs[1], cs[0])',
                  'func three(var a: Crate, var o: Crate, var b: Crate) {\n@LATE@\n}', ''),
}
NEAR = {
    'elements': ('run(cs[0], cs[1])', '', ''),
    'elementsval': ('run(cs[i], cs[i + 1])', '', ''),
    'fields': ('run(w.c, w.d)', '', ''),
    'receivers': ('w.c.with(w.d)', '', ''),
    'middles': ('mid(cs[0], cs[1])', 'func mid(var x: Crate, var y: Crate) { run(x, y) }', ''),
    # One place twice, and a function that reads its view before the change.
    'harmless': ('early(w.c, w.c)', 'func early(var a: Crate, var b: Crate) {\n'
                 '    val v = a.hs.view()\n    println(v[1].note.upper())\n    b.more()\n}', ''),
    # What the one place holds twice is not what the change ends.
    'otherpart': ('part(w.c, w.c)', 'func part(var a: Crate, var b: Crate) {\n'
                  '    val v = a.hs.view()\n    b.t = name(8)\n    println(v[1].note.upper())\n}', ''),
}
# One argument lies in the other, and the function names another element of
# it itself.
NEAR_ONCE = {
    'below': ('into(cs[0], cs)', 'func into(var a: Crate, var l: [Crate]) {\n'
              '    val v = a.hs.view()\n    l[1].more()\n    println(v[1].note.upper())\n}', ''),
}


def indent(text, by):
    return '\n'.join(' ' * by + line for line in text.split('\n'))


def program(body, call):
    stmt, more, desk = {**CALLS, **NEAR, **NEAR_ONCE}[call]
    text = BODIES[body]
    lines = text.split('\n')
    late = '\n'.join([lines[0], 'o.more()'] + lines[1:])
    in_self = re.sub(r'\ba\.', 'self.', text)
    src = HEAD.replace('@SELF@', indent(in_self, 8)).replace('@DESK@', desk)
    src = src.replace('@MORE@', more).replace('@CALL@', stmt)
    return src.replace('@BODY@', indent(text, 4)).replace('@LATE@', indent(late, 4))


def cells():
    out = [(b, c) for b in BODIES for c in list(CALLS) + list(NEAR)
           if not (c in ('harmless', 'otherpart') and b != 'grow')]
    return out + [('grow', c) for c in NEAR_ONCE]


def run(cmd, cwd):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def one(job):
    a, body, call = job
    d = os.path.join(a.work, '%s-%s' % (body, call))
    os.makedirs(d)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(body, call))
    modes = []
    for m in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict']):
        rc, o, e = run([a.ironc, 'check'] + m + ['p.iron'], d)
        codes = sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))
        modes.append('accepted' if rc == 0 else ','.join(codes) or 'rc=%d' % rc)
    right = call in NEAR or call in NEAR_ONCE
    flags = ['--borrow-check=off'] if modes[0] == 'accepted' else ['--no-borrow-check']
    rc, o, e = run([a.ironc, 'build'] + flags + ['p.iron', '-o', 'p'], d)
    if rc != 0:
        end = 'no-build'
    else:
        rc, o, e = run(['valgrind', '-q', '--error-exitcode=9', './p'], d)
        end = ('invalid' if 'Invalid read' in e or 'Invalid write' in e else
               'pinned' if 'value changed while a view of it is in use' in e else
               'clean' if rc == 0 and o.rstrip().endswith('end') else 'rc=%d' % rc)
    problems = []
    opened = False
    if right:
        if modes[0] != 'accepted':
            problems.append('a near miss is rejected: %s' % modes[0])
        elif end != 'clean':
            problems.append('a near miss ends %s' % end)
    else:
        want = ('E0328', 'E0328,E0377') if call == 'name' else ('E0377',)
        for m, label in zip(modes, ('off', 'on', 'strict')):
            if label == 'off' and m == 'accepted':
                opened = True
            elif m not in want:
                problems.append('%s: %s, expected %s' % (label, m, want[0]))
        # (`name` is E0328, an error that --no-borrow-check leaves on.)
        if call != 'name' and end not in ('invalid', 'pinned'):
            problems.append('built without the rule it ends %s, expected an invalid read or a stop' % end)
        if opened and not a.expect_open:
            problems.append('accepted without the checker')
    shutil.rmtree(d)
    return '%s-%s' % (body, call), problems, opened, modes, end


def main():
    p = argparse.ArgumentParser()
    p.add_argument('ironc')
    p.add_argument('work')
    p.add_argument('-j', type=int, default=4)
    p.add_argument('--stride', type=int, default=1)
    p.add_argument('--only', default='')
    p.add_argument('--expect-open', action='store_true')
    a = p.parse_args()
    a.ironc, a.work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    if not shutil.which('valgrind'):
        print('place_given_twice_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    jobs = [(a, b, c) for b, c in cells() if a.only in '%s-%s' % (b, c)][::a.stride]
    with ThreadPoolExecutor(max_workers=a.j) as ex:
        results = list(ex.map(one, jobs))
    bad = opened = 0
    for name, problems, was_open, modes, end in results:
        for t in problems:
            print('FAIL %s: %s [%s, %s]' % (name, t, ' | '.join(modes), end))
        bad += bool(problems)
        opened += was_open
    print('%d programs, %d accepted by a plain check, %d failed' % (len(results), opened, bad))
    if bad:
        return 1
    print('place_given_twice_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
