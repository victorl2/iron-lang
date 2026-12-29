#!/usr/bin/env python3
"""Two parameters that are one place only when the program runs (#3001).

A function takes a view of a part of one parameter, changes that part of
another and reads the view. The call that is written with one place twice is
an error of every build; `run(cs[i], cs[j])` is not, since it is right when
the two differ. So the compiled function pins the view over the change
(view_pin_params_overlap in lir_optimize.c). One program for every

  change   what the view is of and what changes it
  route    how the two parameters come to be one place
  same     whether they are

and requires that a plain check accepts it, that no program reads or writes
freed memory under valgrind, that one whose change ends what the view reads
stops ("value changed while a view of it is in use") when the two are one
place, and that every other one runs to its end and prints what the view
showed when it was taken.

Usage: matrix.py IRONC WORKDIR [-j N] [--stride N] [--only TEXT] [--release]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HEAD = '''func name(i: Int) -> String { return "name number {i} long enough for the heap" }
func idx(i: Int) -> Int { return i }
object Holder {
    var note: String
    init(i: Int) { self.note = name(i + 10) }
}
object Crate {
    var hs: [Holder]
    var ns: [Int]
    var ss: [String]
    var sub: [[Int]]
    var fa: [Holder; 2]
    var bv: [Holder; <=4]
    var t: String
    var bs: [UInt8]
    var ot: String?
    init() {
        self.bs = [UInt8(1), UInt8(2)]
        self.ot = name(11)
        self.hs = [Holder(1), Holder(2)]
        self.ns = [1, 2]
        self.ss = [name(6), name(7)]
        self.sub = [[1, 2], [3]]
        self.fa = [Holder(3), Holder(4)]
        self.bv = [Holder(5), Holder(6)]
        self.t = name(5)
    }
    func more() { for i in range(40) { self.hs.push(Holder(i)) } }
    func beside(var b: Crate) {
@SELF@
    }
}
object Desk {
    var c: Crate
    init() { self.c = Crate() }
}
func given(f: func() -> Void) { f() }
func setone(var l: [String]) { l[0] = name(9) }
func renew(var h: Holder) { h = Holder(8) }
func run(var a: Crate, var b: Crate) {
@BODY@
}
func middle(var x: Crate, var y: Crate) { run(x, y) }
func inside(var x: Desk, var y: Crate) { run(x.c, y) }
func within(var a: Crate, var all: [Crate], k: Int) {
@WITHIN@
}
func handed(v: View[@ELEM@], var b: Crate) {
@HANDED@
}
func hands(var a: Crate, var b: Crate) { handed(@VIEW@, b) }
func main() {
    var cs: [Crate] = [Crate(), Crate()]
    var ds: [Desk] = [Desk(), Desk()]
    val i = idx(0)
    val j = idx(@J@)
    @CALL@
    println("end")
}
'''

# view of `a`; change of `b`; what is read; elements; does the change end it
CHANGES = {
    'grow': ('a.hs.view()', 'b.more()', 'v[1].note', 'Holder', True),
    'push': ('a.ns.view()', 'for q in range(50) { b.ns.push(q) }', '"{v[1]}"', 'Int', True),
    'slice': ('a.hs.view().slice(1, 2)', 'b.more()', 'v[0].note', 'Holder', True),
    'remove': ('a.hs.view()', 'b.hs.remove(0)', 'v[1].note', 'Holder', True),
    'relist': ('a.ns.view()', 'b.ns = [7]', '"{v[1]}"', 'Int', True),
    'whole': ('a.hs.view()', 'b = Crate()', 'v[1].note', 'Holder', True),
    'taken': ('a.hs.view()', 'if b.ns.len() > 0 {\n    val w = b.hs.take()\n}', 'v[1].note',
              'Holder', True),
    'inner': ('a.sub[0].view()', 'b.sub[0] = [9]', '"{v[1]}"', 'Int', True),
    'innerpop': ('a.sub[1].view()', 'if b.ns.len() > 0 {\n    val w = b.sub.pop()\n}', '"{v[0]}"',
                 'Int', True),
    'text': ('a.t.bytes()', 'b.t = name(77)', 'v.to_string()', 'UInt8', True),
    'element': ('a.ss[0].bytes()', 'b.ss[0] = name(9)', 'v.to_string()', 'UInt8', True),
    'elementfn': ('a.ss[0].bytes()', 'setone(b.ss)', 'v.to_string()', 'UInt8', True),
    'field': ('a.hs[0].note.bytes()', 'b.hs[0] = Holder(9)', 'v.to_string()', 'UInt8', True),
    'fieldfn': ('a.hs[0].note.bytes()', 'renew(b.hs[0])', 'v.to_string()', 'UInt8', True),
    'clear': ('a.hs[0].note.bytes()', 'b.hs.clear()', 'v.to_string()', 'UInt8', True),
    'fixed': ('a.fa[0].note.bytes()', 'b.fa[0] = Holder(9)', 'v.to_string()', 'UInt8', True),
    'bounded': ('a.bv[1].note.bytes()', 'b.bv.pop()', 'v.to_string()', 'UInt8', True),
    # The views of bytes, which are pinned by what a change may free (#3508).
    'bytes': ('a.bs.view()', 'for q in range(50) { b.bs.push(3) }', '"{v[1]}"', 'UInt8', True),
    'byteslist': ('a.bs.view()', 'b.bs = [UInt8(7)]', '"{v[1]}"', 'UInt8', True),
    'byteswhole': ('a.bs.view()', 'b = Crate()', '"{v[1]}"', 'UInt8', True),
    'bytestaken': ('a.bs.view()', 'if b.ns.len() > 0 {\n    val w = b.bs.take()\n}', '"{v[1]}"',
                   'UInt8', True),
    'textwhole': ('a.t.bytes()', 'b = Crate()', 'v.to_string()', 'UInt8', True),
    'textgiven': ('a.t.bytes()', 'given(func() { b.t = name(78) })', 'v.to_string()', 'UInt8', True),
    'loop': ('a.hs.view()', 'for q in range(2) { b.more() }', 'v[1].note', 'Holder', True),
    # Nothing the view reads is moved or freed.
    'other': ('a.hs.view()', 'b.t = name(8)', 'v[1].note', 'Holder', False),
    'otherelement': ('a.sub[0].view()', 'b.sub[1] = [9]', '"{v[1]}"', 'Int', False),
    'outer': ('a.sub[0].view()', 'for q in range(30) { b.sub.push([q]) }', '"{v[1]}"', 'Int', False),
    'numbers': ('a.t.bytes()', 'for q in range(50) { b.ns.push(q) }', 'v.to_string()', 'UInt8', False),
    'numberslist': ('a.bs.view()', 'b.ns = [7]', '"{v[1]}"', 'UInt8', False),
    'behind': ('a.hs[1].note.bytes()', 'b.hs.remove(0)', 'v.to_string()', 'UInt8', False),
    'nothing': ('a.hs.view()', 'if b.ns.len() > 9 { b.more() }', 'v[1].note', 'Holder', False),
    'before': ('a.hs.view()', None, 'v[1].note', 'Holder', False),
}
ROUTES = {
    'elements': 'run(cs[i], cs[j])',
    'sum': 'run(cs[i + 1], cs[1 - j])',
    'receiver': 'cs[i].beside(cs[j])',
    'middle': 'middle(cs[i], cs[j])',
    'inside': 'inside(ds[i], ds[j].c)',
    'within': 'within(cs[i], cs, j)',
    'hands': 'hands(cs[i], cs[j])',
}

# Two writable views, or a view and a writable one of a part of what it is
# of: neither parameter is a `var`, and the write through the one frees what
# a view of an element of the other reads.
WRITABLE = {
    'writable': ('func run2(a: ViewMut[Holder], b: ViewMut[Holder]) {\n    val v = a[0].note.bytes()',
                 'run2(cs[i].hs.view_mut(), cs[j].hs.view_mut())'),
    'writablepart': ('func run2(a: View[Crate], b: ViewMut[Holder]) {\n    val v = a[0].hs[0].note.bytes()',
                     'run2(cs.view(), cs[j].hs.view_mut())'),
}


def indent(text, by):
    return '\n'.join(' ' * by + line for line in text.split('\n'))


def program(change, route, same):
    if change in WRITABLE:
        head, call = WRITABLE[change]
        text = head + '\n    b[0] = Holder(9)\n    println(v.to_string())\n}\nfunc main() {'
        src = program('grow', 'elements', same).replace('func main() {', text)
        return src.replace(ROUTES['elements'], call)
    view, does, read, elem, _ = CHANGES[change]
    after = 'println(%s)' % read
    # The change made after the last read of the view.
    body = [after, 'b.more()'] if does is None else [does, after]
    text = '\n'.join(['val v = ' + view] + body)
    def of(old, new):
        return re.sub(r'\b%s\b(?=[. ])' % old, new, text)
    within = re.sub(r'\bb\b(?=[.) \[])', 'all[k]', text)
    src = HEAD.replace('@SELF@', indent(of('a', 'self'), 8)).replace('@BODY@', indent(text, 4))
    src = src.replace('@WITHIN@', indent(within, 4)).replace('@HANDED@', indent('\n'.join(body), 4))
    src = src.replace('@ELEM@', elem).replace('@VIEW@', view)
    # (`sum` reads 1 - j: the same place for j = 0 as well.)
    return src.replace('@J@', '0' if same else '1').replace('@CALL@', ROUTES[route])


def run(cmd, cwd):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300,
                           errors='replace')
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -99, '', 'TIMEOUT'


def one(job):
    a, change, route, same = job
    name = '%s-%s-%s' % (change, route, 'same' if same else 'two')
    d = os.path.join(a.work, name)
    os.makedirs(d)
    with open(os.path.join(d, 'p.iron'), 'w') as f:
        f.write(program(change, route, same))
    rc, o, e = run([a.ironc, 'build', '--borrow-check=off'] + (['--release'] if a.release else []) + ['p.iron', '-o', 'p'], d)
    if rc != 0:
        return name, 'not accepted: ' + (o + e)[:600]
    rc, o, e = run(['valgrind', '-q', '--error-exitcode=9', './p'], d)
    shutil.rmtree(d)
    if 'Invalid' in e or rc == 9:
        return name, 'reads or writes freed memory'
    if same and (change in WRITABLE or CHANGES[change][4]):
        if rc == 0 or 'value changed while a view of it is in use' not in e:
            return name, 'does not stop (exit %d): %s' % (rc, (o + e)[-200:])
        return name, None
    want = {'"{v[1]}"': '2', '"{v[0]}"': '3'}.get(CHANGES.get(change, [''] * 3)[2], 'name number ')
    if rc != 0 or not o.startswith(want) or not o.endswith('end\n'):
        return name, 'expected its output (exit %d): %s' % (rc, (o + e)[-300:])
    return name, None


def main():
    p = argparse.ArgumentParser()
    p.add_argument('ironc')
    p.add_argument('work')
    p.add_argument('-j', type=int, default=4)
    p.add_argument('--stride', type=int, default=1)
    p.add_argument('--only', default='')
    p.add_argument('--release', action='store_true')
    a = p.parse_args()
    a.ironc, a.work = os.path.abspath(a.ironc), os.path.abspath(a.work)
    if not shutil.which('valgrind'):
        print('view_param_pins_matrix SKIPPED (no valgrind)')
        return 0
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(a.work)
    pairs = [(c, r) for c in CHANGES for r in ROUTES] + [(c, 'views') for c in WRITABLE]
    jobs = [(a, c, r, s) for c, r in pairs for s in (True, False)
            if a.only in '%s-%s-%s' % (c, r, 'same' if s else 'two')][::a.stride]
    with ThreadPoolExecutor(max_workers=a.j) as ex:
        results = list(ex.map(one, jobs))
    bad = [(n, t) for n, t in results if t]
    for n, t in bad:
        print('FAIL %s: %s' % (n, t))
    print('%d programs, %d failed' % (len(results), len(bad)))
    print('view_param_pins_matrix %s' % ('FAILED' if bad else 'OK'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
