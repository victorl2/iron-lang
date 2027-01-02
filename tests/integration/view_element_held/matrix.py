#!/usr/bin/env python3
"""A change under a pointer to an element reached through a view is E0377 on every build (#2821).

An element given to a `*T` parameter by its place in a list pins the list:
a later argument or the callee that grows, clears or replaces the list
stops the program (#543, #2791). The same element reached through a view,
`two(v[1], grow(ys))` with `val v = ys.view()`, has no list to pin: a view
carries a buffer. The checker reported E0377, a build without the checker accepted the
program and the callee read the buffer the list had given back. The report
is now one of every build, for a view of anything: a local, a parameter, a
field of the receiver, a field of a local, a list in an element.

This writes one program for every combination that makes sense of

  source   what the view is a view of: a local list, a `var` parameter, a
           field of the receiver, a field of a local object, a list in an
           element of a local list, a global list; and a field of a `var`
           parameter while the change is made through a second `var`
           parameter that the caller gives the same object for
           (`run(cs[0], cs[0])`: the error is at that call)
  view     how the element is reached: a view bound to a `val`, a slice
           bound to a `val`, a writable view bound to a `var`, a writable
           view with no name (the address of an element of a view with no
           name is E0270 and E0267, so that one is a receiver)
  operand  how the element is given: to a `*T` and to a `?*T` parameter,
           a field of it to a `*String` parameter, through a function
           that returns the pointer it is given, to a method, to a
           lambda, to a function value; as the receiver of a method, to a
           `var` parameter and to a `var` parameter of a method called
           through an interface (a writable view); as the second of two
           elements given to a function that returns it, whose first the
           inner call alone holds (`two(pick(v[0], v[1]), n)`); in an
           object that keeps the pointer, made with `heap`, with `shared`
           and copied with `copy()`; as the receiver of a method of the
           library that reads an array of fixed size where it lies; and
           four that are no pointer: the receiver of a `readonly` method
           and of a method of String (through a read-only view, through a
           writable view, and of the String behind a pointer that came
           back out of a function), which read a copy
  change   what runs under the pointer: a later argument that grows the
           list, clears it, pops from it, replaces it, the growth inside
           another call, a method of the object that grows its field, a
           callee that is given the list and grows it; and the near
           misses: a later argument that changes nothing, or that grows
           another list

and requires

  - a change: `ironc check` reports E0377 (or E0370, where the view and
    the list are given to one function) with the checker off, with
    `--borrow-check=on` and with `strict`; built with `--no-borrow-check`
    the program makes an invalid read under valgrind or does not print
    the note of the element (--prove: that is what makes the rejection a
    right one; a cleared slot reads as an empty String). Two parameters
    that are one object (`alias`) stop it at the change, since the element
    is pinned while the call has it (#3214). A pointer that
    has come back out of the call it was lent to stops the program at its
    first read instead (#2998), in a near miss too, as by the name of the
    list;
  - a near miss: accepted in the three modes, and a build without the checker runs to
    its end under valgrind with no invalid read and prints the note. The
    receiver that is read out of a copy, and the change of another
    element, are accepted by a check with the checker off whatever runs beside them and
    run the same way (the checker compares places without their
    subscripts and holds a receiver: only the check with the checker off is asked). The
    pointer that comes back out of a function (`two(first(v[1]), n)`) is
    E0376 with the checker whatever runs beside it (#2754), so only the
    check with the checker off is asked there.

A view parameter is not a source here: a function cannot be given a view
and the list it is a view of (E0370), so what runs under the pointer
reaches the list by a global (#2840) or by a shared handle (#2963).

  matrix.py IRONC WORKDIR [-j N] [--list] [--only SUBSTRING] [--stride N]
            [--expect-open] [--verdicts] [--prove]

--stride N takes every Nth program (the suite runs a part; the whole
matrix is run by hand when the rule changes). --expect-open is for a
compiler from before #2821: a change that a check with the checker off accepts is counted
and is no failure, and must then fail in a build without the checker as --prove says.
"""
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
object Holder {
    var note: String
    var n: Int
    var fa: [String; 2]
    init(i: Int) {
        self.note = name(i + 10)
        self.n = i
        self.fa = [name(i + 10), name(i + 10)]
    }
    func poke(k: Int) {
        self.n = self.n + k
        println(self.note.upper())
    }
    readonly func peek(k: Int) -> Int { return self.note.len() + k }
}
object Keep {
    val p: *Holder
    init(p: *Holder) { self.p = p }
}
func usek(k: Keep, n: Int) { println(k.p.note.upper()) }
func useks(k: shared Keep, n: Int) { println(k.p.note.upper()) }
func pick(p: *Holder, q: *Holder) -> *Holder { return q }
func text(n: Int) -> String { return "number 12" }
func whole(n: Int) -> String { return name(12) }
object Crate {
    var hs: [Holder]
    init() { self.hs = [Holder(1), Holder(2)] }
    func more() -> Int {
        for i in range(40) { self.hs.push(Holder(i)) }
        return 1
    }
}
interface Sink { func sink(var h: Holder, n: Int) }
object Drain impl Sink {
    var k: Int
    init(k: Int) { self.k = k }
    func sink(var h: Holder, n: Int) {
        h.n = h.n + n
        println(h.note.upper())
    }
}
object Taker {
    var k: Int
    init(k: Int) { self.k = k }
    func take(p: *Holder, n: Int) { println(p.note.upper()) }
}
func two(p: *Holder, n: Int) { println(p.note.upper()) }
func opt(p: ?*Holder, n: Int) {
    if p != null { println(p.note.upper()) }
}
func ps(p: *String, n: Int) { println(p.upper()) }
func twov(var p: Holder, n: Int) {
    p.n = p.n + n
    println(p.note.upper())
}
func first(p: *Holder) -> *Holder { return p }
func grows(p: *Holder, var l: [Holder]) {
    for i in range(40) { l.push(Holder(i)) }
    println(p.note.upper())
}
func grl(var l: [Holder]) -> Int {
    for i in range(40) { l.push(Holder(i)) }
    return 1
}
func clr(var l: [Holder]) -> Int {
    l.clear()
    return 1
}
func popl(var l: [Holder]) -> Int {
    l.pop()
    return 1
}
func setl(var l: [Holder]) -> Int {
    l = [Holder(7), Holder(8), Holder(9)]
    return 1
}
func none() -> Int { return 1 }
func id(n: Int) -> Int { return n }
'''

SOURCES = ['local', 'param', 'field', 'localfield', 'inner', 'global', 'alias']
VIEWS = ['named', 'slice', 'mut', 'mutunnamed']
NOTE = 'NAME NUMBER 12 LONG ENOUGH FOR THE HEAP'
EXPECT_OPEN = False
OPERANDS = ['ptr', 'optptr', 'fieldptr', 'carried', 'method', 'lambda', 'value', 'receiver',
            'varparam', 'ifacevar', 'masked', 'heapkept', 'sharedkept', 'copykept', 'arraymethod',
            'readonly', 'stringmethod', 'stringmut', 'stringptr']
# Read out of a copy: no pointer is held, whatever runs beside it.
COPIED = ('readonly', 'stringmethod', 'stringmut', 'stringptr')
# The pointer comes back out of a call: E0376 with the checker (#2754).
RETURNED = ('carried', 'masked', 'heapkept', 'sharedkept', 'copykept')
# The pointer is read after the call it was lent to has returned, which
# stops the program whatever runs beside it, as by the name of the list
# (#2998).
OUTLIVES = RETURNED + ('stringptr',)
# Reached through a writable view.
WRITABLE = ('receiver', 'varparam', 'ifacevar', 'stringmut')
CHANGES = ['grow', 'clear', 'pop', 'assign', 'nested', 'object', 'callee']
NEAR = ['nothing', 'other']

LIST = {'local': 'ys', 'param': 'ys', 'field': 'self.hs', 'localfield': 'c.hs',
        'inner': 'cs[0].hs', 'global': 'gys', 'alias': 'a.hs'}
# What the change names, where that is not what the view is taken of.
CHANGED = {'alias': 'b.hs'}


def program(source, view, operand, change):
    """The program, or None when the combination says nothing."""
    lst = LIST[source]
    writable = view in ('mut', 'mutunnamed')
    if (operand in WRITABLE) != writable:
        return None
    if view == 'mutunnamed' and operand in ('varparam', 'ifacevar', 'stringmut'):
        return None
    if change == 'object' and source not in ('field', 'localfield', 'alias'):
        return None
    if change == 'callee' and operand != 'ptr':
        return None
    # (A view of a global that is read after a call changed the global is
    # E0377 on every build by the rule of #2840, a copy or not: #2965.)
    if operand in COPIED and source == 'global' and change not in NEAR:
        return None
    # The statements that reach the element.
    pre = ''
    if view == 'named':
        pre = '        val v = %s.view()\n' % lst
        elem = 'v[1]'
    elif view == 'mutunnamed':
        elem = '%s.view_mut()[1]' % lst
    elif view == 'slice':
        pre = '        val v = %s.view().slice(0, 2)\n' % lst
        elem = 'v[1]'
    else:
        pre = '        var v = %s.view_mut()\n' % lst
        elem = 'v[1]'
    chg = CHANGED.get(source, lst)
    late = {'grow': 'grl(%s)' % chg, 'clear': 'clr(%s)' % chg, 'pop': 'popl(%s)' % chg,
            'assign': 'setl(%s)' % chg, 'nested': 'id(grl(%s))' % chg,
            'object': '%s.more()' % chg[:-3], 'callee': chg,
            'nothing': 'none()', 'other': 'grl(zs)'}[change]
    if change == 'other':
        pre = '        var zs: [Holder] = [Holder(5)]\n' + pre
    if change == 'callee':
        stmt = 'grows(%s, %s)' % (elem, late)
    elif operand == 'ptr':
        stmt = 'two(%s, %s)' % (elem, late)
    elif operand == 'optptr':
        stmt = 'opt(%s, %s)' % (elem, late)
    elif operand == 'fieldptr':
        stmt = 'ps(%s.note, %s)' % (elem, late)
    elif operand == 'carried':
        stmt = 'two(first(%s), %s)' % (elem, late)
    elif operand == 'method':
        pre += '        var k = Taker(1)\n'
        stmt = 'k.take(%s, %s)' % (elem, late)
    elif operand == 'lambda':
        pre += '        val f = func(p: *Holder, n: Int) { println(p.note.upper()) }\n'
        stmt = 'f(%s, %s)' % (elem, late)
    elif operand == 'value':
        pre += '        val f = two\n'
        stmt = 'f(%s, %s)' % (elem, late)
    elif operand == 'ifacevar':
        pre += '        var k: Sink = Drain(1)\n'
        stmt = 'k.sink(%s, %s)' % (elem, late)
    elif operand == 'masked':
        stmt = 'two(pick(v[0], %s), %s)' % (elem, late)
    elif operand == 'heapkept':
        stmt = 'usek(heap Keep(%s), %s)' % (elem, late)
    elif operand == 'sharedkept':
        stmt = 'useks(shared Keep(%s), %s)' % (elem, late)
    elif operand == 'copykept':
        stmt = 'usek(Keep(%s).copy(), %s)' % (elem, late)
    elif operand == 'arraymethod':
        stmt = 'if %s.fa.contains(whole(%s)) { println(name(12).upper()) }' % (elem, late)
    elif operand in ('stringmethod', 'stringmut'):
        stmt = 'if %s.note.contains(text(%s)) { println(name(12).upper()) }' % (elem, late)
    elif operand == 'stringptr':
        stmt = ('if first(%s).note.contains(text(%s)) { println(name(12).upper()) }'
                % (elem, late))
    elif operand == 'readonly':
        stmt = 'if %s.peek(%s) > 0 { println(name(12).upper()) }' % (elem, late)
    elif operand == 'receiver':
        stmt = '%s.poke(%s)' % (elem, late)
    else:
        stmt = 'twov(%s, %s)' % (elem, late)
    body = '%s        %s\n        println("end")\n' % (pre, stmt)
    src = HEAD
    if source == 'local':
        src += ('func run() {\n        var ys: [Holder] = [Holder(1), Holder(2)]\n%s}\n'
                'func main() { run() }\n' % body)
    elif source == 'param':
        src += ('func run(var ys: [Holder]) {\n%s}\n'
                'func main() {\n    var ys: [Holder] = [Holder(1), Holder(2)]\n    run(ys)\n}\n'
                % body)
    elif source == 'field':
        src += ('object Desk {\n    var hs: [Holder]\n'
                '    init() { self.hs = [Holder(1), Holder(2)] }\n'
                '    func more() -> Int {\n        for i in range(40) { self.hs.push(Holder(i)) }\n'
                '        return 1\n    }\n    func run() {\n%s    }\n}\n'
                'func main() {\n    var d = Desk()\n    d.run()\n}\n' % body)
    elif source == 'localfield':
        src += 'func run() {\n        var c = Crate()\n%s}\nfunc main() { run() }\n' % body
    elif source == 'alias':
        src += ('func run(var a: Crate, var b: Crate) {\n%s}\n'
                'func main() {\n    var cs: [Crate] = [Crate(), Crate()]\n'
                '    run(cs[0], cs[0])\n}\n' % body)
    elif source == 'inner':
        src += ('func run() {\n        var cs: [Crate] = [Crate(), Crate()]\n%s}\n'
                'func main() { run() }\n' % body)
    else:
        src += ('var gys: [Holder] = [Holder(1), Holder(2)]\nfunc run() {\n%s}\n'
                'func main() { run() }\n' % body)
    return src


def matrix():
    out = []
    for source in SOURCES:
        for view in VIEWS:
            for operand in OPERANDS:
                for change in CHANGES + NEAR:
                    if program(source, view, operand, change) is not None:
                        out.append(('%s-%s-%s-%s' % (source, view, operand, change),
                                    source, view, operand, change))
    return out


def run(cmd, cwd, timeout=300):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def check(ironc, d, mode):
    rc, o, e = run([ironc, 'check'] + mode + ['p.iron'], d)
    if rc == 0:
        return 'accepted'
    return ','.join(sorted(set(re.findall(r'error\[(E\d+)\]', o + e)))) or 'rc=%d' % rc


def built(ironc, d, flags, valgrind):
    rc, o, e = run([ironc, 'build', '--borrow-check=off'] + flags + ['p.iron', '-o', 'p'], d)
    if rc != 0:
        return 'no-build: ' + (o + e).strip()[-300:]
    rc, o, e = run([valgrind, '-q', '--error-exitcode=9', './p'], d)
    if 'Invalid read' in e or 'Invalid write' in e:
        return 'invalid'
    if rc == 0 and o.rstrip().endswith('end'):
        return 'clean' if NOTE in o else 'wrong'
    if rc != 0 and 'stale pointer dereference' in e:
        return 'stopped'
    if rc != 0 and 'value changed while a view of it is in use' in e:
        return 'pinned'
    return 'rc=%d: %s' % (rc, (e.strip() or o.strip())[:200])


def one(args):
    ironc, work, name, source, view, operand, change, valgrind, prove = args
    d = os.path.join(work, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(source, view, operand, change))
    modes = [check(ironc, d, m) for m in (['--borrow-check=off'], ['--borrow-check=on'], ['--borrow-check=strict'])]
    problems, opens = [], []
    verdict = ' | '.join(modes)
    if change in NEAR or operand in COPIED:
        if operand in RETURNED + ('stringptr',) and modes[1:] == ['E0376', 'E0376']:
            modes[1:] = ['accepted', 'accepted']
        if operand in COPIED and change not in NEAR:
            modes[1:] = ['accepted', 'accepted']
        if modes != ['accepted'] * 3:
            problems.append('a near miss is rejected: %s' % verdict)
        else:
            end = built(ironc, d, [], valgrind)
            verdict += ' | ' + end
            if end != ('stopped' if operand in OUTLIVES else 'clean'):
                problems.append('a near miss ends %s' % end)
        return name, problems, opens, verdict
    for m, label in zip(modes, ('default', 'on', 'strict')):
        if m in ('E0377', 'E0370', 'E0370,E0377'):
            continue
        if operand in RETURNED and label != 'default' and m == 'E0376,E0377':
            continue
        # (Before #2821 `heap` and `shared` hid the pointer from the hold.)
        if EXPECT_OPEN and operand in RETURNED and label != 'default' and m == 'E0376':
            continue
        if m == 'accepted' and label == 'default':
            opens.append('accepted by a check with the checker off')
        else:
            problems.append('%s: %s, expected E0377' % (label, m))
    # (The Strings of the array a `pop` let go are given back, and the
    # String the argument makes takes their place in the heap: the freed
    # bytes are read and compare equal, with nothing for valgrind to see.)
    shown = (operand, change) != ('arraymethod', 'pop')
    if shown and (prove or opens):
        end = built(ironc, d, ['--no-borrow-check'] if not opens else [], valgrind)
        verdict += ' | ' + end
        if operand in OUTLIVES:
            if end != 'stopped':
                problems.append('the program ends %s, expected the stop of a stale pointer' % end)
        elif source == 'alias':
            if end != 'pinned':
                problems.append('the program ends %s, expected the stop at the pinned element' % end)
        elif end not in ('invalid', 'wrong'):
            problems.append('the program ends %s, expected an invalid read' % end)
    return name, problems, opens, verdict


def main():
    argv = sys.argv[1:]
    jobs, only, stride = 4, None, 1
    listing = expect_open = verdicts = prove = False
    pos = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j':
            jobs = int(argv[i + 1]); i += 1
        elif a == '--only':
            only = argv[i + 1]; i += 1
        elif a == '--stride':
            stride = int(argv[i + 1]); i += 1
        elif a == '--list':
            listing = True
        elif a == '--expect-open':
            expect_open = True
            global EXPECT_OPEN
            EXPECT_OPEN = True
        elif a == '--verdicts':
            verdicts = True
        elif a == '--prove':
            prove = True
        else:
            pos.append(a)
        i += 1
    cells = matrix()
    if only:
        cells = [c for c in cells if only in c[0]]
    cells = cells[::stride]
    if listing:
        for c in cells:
            print(c[0])
        return 0
    if len(pos) != 2:
        print(__doc__)
        return 2
    ironc, work = os.path.abspath(pos[0]), os.path.abspath(pos[1])
    valgrind = shutil.which('valgrind')
    if not valgrind:
        print('view_element_held_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with ThreadPoolExecutor(max_workers=jobs) as ex:
        results = list(ex.map(one, [(ironc, work) + c + (valgrind, prove) for c in cells]))
    bad = n_open = 0
    for name, problems, opens, verdict in results:
        if verdicts:
            print('%-40s %s' % (name, verdict))
        for p in problems:
            print('FAIL %s: %s' % (name, p))
        for p in opens:
            print('%s %s: %s' % ('open' if expect_open else 'FAIL', name, p))
        bad += len(problems) > 0 or (len(opens) > 0 and not expect_open)
        n_open += len(opens) > 0
    print('%d programs, %d accepted by a check with the checker off, %d failed' % (len(results), n_open, bad))
    if bad:
        return 1
    print('view_element_held_matrix OK')
    return 0


if __name__ == '__main__':
    sys.exit(main())
